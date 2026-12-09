// Shared engine for the git-remote-ipfs / git-remote-ipns helper binaries.
// Included via `include!` from thin bin shims in the same directory.
//
// Mirrors cmd/git-remote-ipfs/git-remote-ipfs.c exactly: same remote-helper
// `connect` protocol, same bundle materialization, same ipns push flow.
// Difference: blobs move through the `cipfs` crate in-process (add_bytes /
// cat against a started node) instead of shelling out to `c-ipfs cat/add`.
// IPNS resolve/publish still goes through the `cipfs` CLI (FFI bindings for
// namesys are not exposed yet) and git ops through `git`.

use std::io::{Read, Write};
use std::path::PathBuf;
use std::process::{Command, Stdio};

fn die(msg: &str) -> ! {
    eprintln!("git-remote-ipfs: {msg}");
    std::process::exit(1);
}

/// Minimal blocking HTTP GET against the local daemon's Kubo API
/// (loopback only, no TLS, no new deps). Returns the body on 200.
/// `CIPFS_API` overrides the default 127.0.0.1:5001.
fn api_cat(cid: &str) -> Option<Vec<u8>> {
    use std::io::{Read, Write};
    let api = std::env::var("CIPFS_API").unwrap_or_else(|_| "127.0.0.1:5001".into());
    let hostport = api.trim_start_matches("http://").trim_end_matches('/').to_string();
    let mut stream = std::net::TcpStream::connect(&hostport).ok()?;
    stream.set_read_timeout(Some(std::time::Duration::from_secs(150))).ok()?;
    stream
        .write_all(
            format!(
                "GET /api/v0/cat?arg={} HTTP/1.1\r\nHost: {}\r\nConnection: close\r\n\r\n",
                cid, hostport
            )
            .as_bytes(),
        )
        .ok()?;
    let mut raw = Vec::new();
    stream.read_to_end(&mut raw).ok()?;
    let header_end = raw.windows(4).position(|w| w == b"\r\n\r\n")?;
    let status = std::str::from_utf8(&raw[..header_end]).ok()?.split_whitespace().nth(1)?;
    if status != "200" {
        return None;
    }
    let body = raw[header_end + 4..].to_vec();
    // de-chunk if the daemon chunked the response
    if std::str::from_utf8(&raw[..header_end]).ok()?.to_ascii_lowercase().contains("transfer-encoding: chunked")
    {
        let mut out = Vec::with_capacity(body.len());
        let mut pos = 0;
        while pos < body.len() {
            let eol = body[pos..].iter().position(|&b| b == b'\n')? + pos;
            let size = usize::from_str_radix(std::str::from_utf8(&body[pos..eol]).ok()?.trim(), 16).ok()?;
            if size == 0 {
                break;
            }
            let start = eol + 1;
            out.extend_from_slice(&body[start..start + size]);
            pos = start + size + 2; // skip trailing CRLF
        }
        Some(out)
    } else {
        Some(body)
    }
}

/// The C CLI (c-ipfs) — carries `name resolve/publish`, which the rust
/// `cipfs` CLI subset does not implement yet.
fn cipfs_c_cli() -> String {
    std::env::var("CIPFS_C").unwrap_or_else(|_| "c-ipfs".into())
}

fn repo_path() -> PathBuf {
    if let Ok(p) = std::env::var("IPFS_PATH") {
        return p.into();
    }
    // match the C CLI default: ~/.c-ipfs (~/.ipfs usually belongs to a
    // kubo install — repo/init.c)
    let home = std::env::var("HOME").unwrap_or_else(|_| ".".into());
    PathBuf::from(home).join(".c-ipfs")
}

/// Read one LF-terminated command byte-at-a-time (no BufReader over-read;
/// everything after the final command line is pkt-line relay data).
fn read_line_byte_at_a_time(out: &mut String) -> bool {
    out.clear();
    loop {
        let mut b = [0u8; 1];
        match std::io::stdin().read(&mut b) {
            Ok(0) => return !out.is_empty(),
            Ok(_) => {
                if b[0] == b'\n' {
                    return true;
                }
                out.push(b[0] as char);
            }
            Err(e) if e.kind() == std::io::ErrorKind::Interrupted => continue,
            Err(e) => die(&format!("stdin read: {e}")),
        }
    }
}

fn run(args: &[&str]) -> Result<String, String> {
    let out = Command::new(args[0])
        .args(&args[1..])
        .stdin(Stdio::null())
        .output()
        .map_err(|e| format!("exec {}: {e}", args[0]))?;
    if out.status.success() {
        Ok(String::from_utf8_lossy(&out.stdout).into_owned())
    } else {
        Err(String::from_utf8_lossy(&out.stderr).into_owned())
    }
}

fn run_ok(args: &[&str]) -> Result<(), String> {
    run(args).map(|_| ())
}

fn resolve_ipns(name: &str) -> String {
    let tries: usize = std::env::var("GIT_IPFS_RESOLVE_TRIES")
        .ok()
        .and_then(|v| v.parse().ok())
        .filter(|&n| n > 0)
        .unwrap_or(6);
    for i in 0..tries {
        if let Ok(out) = run(&[&cipfs_c_cli(), "name", "resolve", name]) {
            // kubo shape: {"Path":"/ipfs/<cid>"} (may be bare)
            let after = out.find("/ipfs/").map(|p| p + 6);
            let s = after.map(|p| &out[p..]).unwrap_or(out.trim());
            let cid: String = s
                .chars()
                .take_while(|c| !c.is_whitespace() && *c != '"' && *c != '}')
                .collect();
            if !cid.is_empty() {
                return cid;
            }
        }
        if i + 1 < tries {
            std::thread::sleep(std::time::Duration::from_secs(2));
        }
    }
    die("could not resolve ipns name (daemon running? name published?)")
}

/// Relay stdio <-> the git service. Returns the child's exit status.
fn relay_service(service: &str, repodir: &str) -> i32 {
    let mut child = Command::new("git")
        .args([service, repodir])
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .spawn()
        .unwrap_or_else(|e| die(&format!("spawn git {service}: {e}")));

    let child_stdin = child.stdin.take().unwrap();
    let mut child_stdout = child.stdout.take().unwrap();

    // stdin pump thread; child_stdin is dropped (closing the child's stdin)
    // when this closure ends at stdin EOF.
    std::thread::spawn(move || {
        let mut child_stdin = child_stdin;
        let mut buf = [0u8; 65536];
        loop {
            match std::io::stdin().read(&mut buf) {
                Ok(0) => break,
                Ok(n) => {
                    if child_stdin.write_all(&buf[..n]).is_err() {
                        break;
                    }
                }
                Err(ref e) if e.kind() == std::io::ErrorKind::Interrupted => continue,
                Err(_) => break,
            }
        }
    });

    // main thread pumps child -> stdout until the child exits (EOF)
    let mut buf = [0u8; 65536];
    let so = std::io::stdout();
    let mut so = so.lock();
    loop {
        match child_stdout.read(&mut buf) {
            Ok(0) => break,
            Ok(n) => {
                if so.write_all(&buf[..n]).is_err() {
                    break;
                }
                let _ = so.flush();
            }
            Err(ref e) if e.kind() == std::io::ErrorKind::Interrupted => continue,
            Err(_) => break,
        }
    }
    drop(so);

    let st = child.wait().unwrap_or_else(|e| die(&format!("wait git: {e}")));
    st.code().unwrap_or(1)
}

fn main_entry() {
    // git invokes transports with repo-locating env exported (GIT_DIR is
    // RELATIVE — ".git" — which breaks every git child we spawn after our
    // own chdir-equivalent -C). Drop the inherited locator state;
    // GIT_PROTOCOL stays (documented v2 handshake forwarding).
    for v in ["GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_OBJECT_DIRECTORY",
              "GIT_ALTERNATE_OBJECT_DIRECTORIES", "GIT_COMMON_DIR", "GIT_NAMESPACE"] {
        std::env::remove_var(v);
    }
    let argv: Vec<String> = std::env::args().collect();
    if argv.len() < 3 {
        die("usage: git-remote-ipfs <remote-name> <url>");
    }
    let url = &argv[2];

    let (is_ipns, refname) = if let Some(r) = url.strip_prefix("ipfs://") {
        (false, r.to_string())
    } else if let Some(r) = url.strip_prefix("ipns://") {
        (true, r.to_string())
    } else {
        die("unsupported URL scheme (want ipfs:// or ipns://)");
    };
    if refname.is_empty() {
        die("empty URL path");
    }

    let mut line = String::new();
    if !read_line_byte_at_a_time(&mut line) || line != "capabilities" {
        if line.is_empty() {
            return; // EOF before handshake
        }
        die("expected \"capabilities\" handshake");
    }
    let mut so = std::io::stdout();
    so.write_all(b"connect\n\n").unwrap();
    so.flush().unwrap();

    loop {
        if !read_line_byte_at_a_time(&mut line) {
            return;
        }
        let Some(service) = line.strip_prefix("connect ") else {
            continue; // option/state commands we don't implement
        };
        let want_push = service == "git-receive-pack";
        if !want_push && service != "git-upload-pack" {
            let mut so = std::io::stdout();
            so.write_all(b"error unsupported service\n").unwrap();
            std::process::exit(1);
        }
        if want_push && !is_ipns {
            // no connect ack: git treats this as a clean connect failure
            let mut so = std::io::stdout();
            so.write_all(b"error ipfs:// remotes are immutable; push requires ipns://\n").unwrap();
            std::process::exit(1);
        }

        let cid = if is_ipns {
            resolve_ipns(&refname)
        } else {
            refname.clone()
        };

        // materialize the bundle. Cross-node first fetches take ~1-2 min
        // (want round-trip exceeds cat's timeout; the block does land in
        // the blockstore eventually — see the C helper's comment), so
        // retry with backoff. The fetch MUST go through the running
        // daemon's HTTP API: starting a second in-process node here
        // collides with the daemon on the swarm/API ports (SO_REUSEADDR
        // trap) and, worse, its fresh node has no route to the remote
        // peer — the want goes nowhere no matter how often we retry.
        let tmp = std::env::temp_dir().join(format!("git-remote-ipfs-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&tmp);
        std::fs::create_dir_all(&tmp).unwrap_or_else(|e| die(&format!("tmpdir: {e}")));
        let bundle = tmp.join("repo.bundle");

        let mut have = false;
        for attempt in 0..8 {
            // A cat error/empty body is NOT fatal here — it is the retry
            // signal: the block may still be crossing on the daemon's
            // session (the C helper documents the same contract).
            let data = api_cat(&cid).unwrap_or_default();
            let is_bundle = data.starts_with(b"# v") && data.windows(b"git bundle".len()).any(|w| w == b"git bundle");
            if is_bundle {
                std::fs::write(&bundle, &data).unwrap();
                have = true;
                break;
            }
            // root may be a unixfs dir: ls JSON -> repo.bundle entry hash -> cat
            let ls_out = run(&[&cipfs_c_cli(), "ls", &cid]).unwrap_or_default();
            'dir: for entry in ["repo.bundle", "bundle"] {
                if let Some(pos) = ls_out.find(&format!("\"Name\":\"{entry}\"")) {
                    if let Some(hp) = ls_out[pos..].find("\"Hash\"") {
                        let rest = &ls_out[pos + hp..];
                        if let Some(q1) = rest.find('"').and_then(|i| rest[i + 1..].find('"').map(|j| (i, j))) {
                            let hash = &rest[q1.0 + 1..q1.0 + 1 + q1.1];
                            if let Some(d) = api_cat(hash) {
                                if d.starts_with(b"# v") {
                                    std::fs::write(&bundle, &d).unwrap();
                                    have = true;
                                    break 'dir;
                                }
                            }
                        }
                    }
                }
            }
            if have {
                break;
            }
            if attempt + 1 < 8 {
                std::thread::sleep(std::time::Duration::from_secs(15));
            }
        }
        if !have {
            die("could not fetch a git bundle from that CID (want a bundle file or a dir with repo.bundle)");
        }

        let repodir = tmp.join("repo");
        run_ok(&["git", "clone", "--bare", bundle.to_str().unwrap(), repodir.to_str().unwrap()])
            .unwrap_or_else(|_| die("git clone --bare from bundle failed (corrupt bundle?)"));

        // connect ack: empty line tells git to proceed with the service.
        // Without it git waits forever before sending the first packet.
        {
            let mut so = std::io::stdout();
            so.write_all(b"\n").unwrap();
            so.flush().unwrap();
        }

        let svc = service.strip_prefix("git-").unwrap_or(service);
        let rc = relay_service(svc, repodir.to_str().unwrap());

        if want_push && rc == 0 {
            let newbundle = tmp.join("new.bundle");
            run_ok(&[
                "git", "-C", repodir.to_str().unwrap(),
                "bundle", "create", newbundle.to_str().unwrap(), "--all",
            ])
            .unwrap_or_else(|_| die("git bundle create after push failed"));
            let bytes = std::fs::read(&newbundle).unwrap();
            // add through an OFFLINE in-process node: writes the bundle
            // into the shared repo blockstore without binding the swarm
            // or API ports (the daemon owns those).
            let node = cipfs::Node::start(&repo_path(), false)
                .unwrap_or_else(|e| die(&format!("node start: {e}")));
            let newcid = node
                .add_bytes(&bytes)
                .unwrap_or_else(|e| die(&format!("add failed: {e}")));
            let _ = node.stop();
            run_ok(&[&cipfs_c_cli(), "name", "publish", &newcid])
                .unwrap_or_else(|_| die("cipfs name publish failed"));
            eprintln!("git-remote-ipfs: published {newcid} -> ipns://{refname}");
        }

        let _ = std::fs::remove_dir_all(&tmp);
        std::process::exit(rc);
    }
}
