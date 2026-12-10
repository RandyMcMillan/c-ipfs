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
                "dm" => {
            // args: ["nostr", "dm", <send|recv>, flags...]
            let Some(sub) = args.get(2) else { usage() };
            match sub.as_str() {
                "send" => {
                    // cipfs nostr dm send --seckey <hex> --to <peer-hex>
                    //   (--text <msg>|--file <path>) [--kind 4|44] [--relay ws(s)://..]...
                    let mut sk: Option<&str> = None;
                    let mut to: Option<&str> = None;
                    let mut text: Option<&str> = None;
                    let mut file: Option<&str> = None;
                    let mut kind: i64 = 44;
                    let mut relays: Vec<&str> = Vec::new();
                    let mut i = 3;
                    while i < args.len() {
                        match args[i].as_str() {
                            "--seckey" => {
                                sk = args.get(i + 1).map(|s| s.as_str());
                                i += 2;
                            }
                            "--to" => {
                                to = args.get(i + 1).map(|s| s.as_str());
                                i += 2;
                            }
                            "--text" => {
                                text = args.get(i + 1).map(|s| s.as_str());
                                i += 2;
                            }
                            "--file" => {
                                file = args.get(i + 1).map(|s| s.as_str());
                                i += 2;
                            }
                            "--kind" => {
                                kind = args.get(i + 1).and_then(|s| s.parse().ok()).unwrap_or(44);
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
                    let (Some(sk), Some(to)) = (sk, to) else {
                        eprintln!("dm send: --seckey and --to required");
                        return ExitCode::FAILURE;
                    };
                    let body = match (text, file) {
                        (Some(t), _) => t.to_string(),
                        (None, Some(f)) => match std::fs::read_to_string(f) {
                            Ok(s) => s,
                            Err(e) => {
                                eprintln!("dm send: {f}: {e}");
                                return ExitCode::FAILURE;
                            }
                        },
                        (None, None) => {
                            eprintln!("dm send: --text or --file required");
                            return ExitCode::FAILURE;
                        }
                    };
                    if kind == 1059 {
                        // NIP-59 gift wrap: kind-14 rumor -> seal -> wrap
                        cipfs::nostr_giftwrap_send(sk, to, &body).and_then(|ev| {
                            let mut rc = 0;
                            for relay in &relays {
                                if let Err(e) = cipfs::nostr_publish(relay, &ev) {
                                    eprintln!("dm send: publish to {relay} failed: {e}");
                                    rc = 1;
                                }
                            }
                            Ok(rc)
                        })
                    } else {
                    cipfs::nostr_dm_encrypt(sk, to, &body, kind).and_then(|cipher| {
                        let ev = cipfs::nostr_note(sk, &cipher, kind as i32, &[vec![
                            "p".to_string(),
                            to.to_string(),
                        ]])?;
                        let mut rc = 0;
                        for relay in &relays {
                            if let Err(e) = cipfs::nostr_publish(relay, &ev) {
                                eprintln!("dm send: publish to {relay} failed: {e}");
                                rc = 1;
                            }
                        }
                        Ok(rc)
                    })
                    }
                }
                "recv" => {
                    // cipfs nostr dm recv --seckey <hex> [--with <sender-hex>]
                    //   [--limit N] [--relay ws(s)://..]...
                    let mut sk: Option<&str> = None;
                    let mut with: Option<&str> = None;
                    let mut limit: i64 = 25;
                    let mut relays: Vec<&str> = Vec::new();
                    let mut i = 3;
                    while i < args.len() {
                        match args[i].as_str() {
                            "--seckey" => {
                                sk = args.get(i + 1).map(|s| s.as_str());
                                i += 2;
                            }
                            "--with" => {
                                with = args.get(i + 1).map(|s| s.as_str());
                                i += 2;
                            }
                            "--limit" => {
                                limit = args.get(i + 1).and_then(|s| s.parse().ok()).unwrap_or(25);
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
                    let Some(sk) = sk else {
                        eprintln!("dm recv: --seckey required");
                        return ExitCode::FAILURE;
                    };
                    let run = || -> cipfs::Result<i32> {
                    let our_pub = cipfs::nostr_get_public_key(sk)?;
                    let filter = format!(
                        "{{\"kinds\":[4,44,1059],\"#p\":[\"{}\"],\"limit\":{limit}}}",
                        our_pub
                    );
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
                                // NIP-59 gift wrap: unwrap to the rumor;
                                // sender attribution comes from the RUMOR
                                // (the wrap pubkey is an ephemeral key)
                                match cipfs::nostr_giftwrap_recv(sk, ev) {
                                    Ok(rumor) => {
                                        let rs = json_str_field(&rumor, "pubkey").unwrap_or(sender);
                                        if let Some(w) = with {
                                            if rs != w {
                                                continue;
                                            }
                                        }
                                        let rc = json_str_field(&rumor, "content").unwrap_or("");
                                        let esc: String = rc.chars().map(|c| if c == '\n' { ' ' } else { c }).collect();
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
                            match cipfs::nostr_dm_decrypt(sk, sender, content, kind) {
                                Ok(plain) => {
                                    let esc: String =
                                        plain.chars().map(|c| if c == '\n' { ' ' } else { c }).collect();
                                    println!("{sender} {kind} {esc}");
                                    printed += 1;
                                }
                                Err(_) => eprintln!("undecryptable DM kind={kind} from {sender}"),
                            }
                        }
                    }
                    Ok(if printed > 0 { 0 } else { 1 })
                    };
                    run()
                }
                _ => usage(),
            }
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
