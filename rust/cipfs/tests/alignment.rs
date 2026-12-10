#![cfg(feature = "cli")]

//! Alignment tests: the Rust bins must agree with the C bins.
//!
//! The C CLI calls internal APIs while the Rust bins go through the FFI —
//! so beyond bin parity, these tests continuously prove the FFI layer is a
//! faithful facade over the same node machinery.
//!
//! C binaries are located via CIPFS_BIN_DIR (a dir holding `c-ipfs` and
//! `c-gnostr` — e.g. an unpacked release tarball's bin/), falling back to
//! the repo build outputs. Tests skip (pass) when no C binaries exist.

use std::path::PathBuf;
use std::process::Command;

fn c_bin(name: &str) -> Option<PathBuf> {
    if let Ok(d) = std::env::var("CIPFS_BIN_DIR") {
        let p = PathBuf::from(d).join(name);
        if p.exists() {
            return Some(p);
        }
    }
    let root = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../..");
    let p = match name {
        "c-ipfs" => root.join("main/ipfs"),
        "c-gnostr" => root.join("cmd/c-gnostr/c-gnostr"),
        _ => return None,
    };
    p.exists().then_some(p)
}

fn run(bin: &PathBuf, args: &[&str]) -> String {
    run_env(bin, args, None)
}

fn run_env(bin: &PathBuf, args: &[&str], ipfs_path: Option<&std::path::Path>) -> String {
    let fallback = std::env::temp_dir().join(format!("cipfs-align-{}", std::process::id()));
    let mut cmd = Command::new(bin);
    cmd.args(args)
        .env("IPFS_PATH", ipfs_path.unwrap_or(&fallback));
    let out = cmd.output().expect("spawn");
    String::from_utf8_lossy(&out.stdout).into_owned()
}

fn fresh(tag: &str) -> PathBuf {
    let p = std::env::temp_dir().join(format!(
        "cipfs-align-{tag}-{}-{}",
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_nanos()
    ));
    let _ = std::fs::remove_dir_all(&p);
    p
}

#[test]
fn version_first_line_aligned() {
    let Some(cipfs_c) = c_bin("c-ipfs") else {
        eprintln!("skip: no C c-ipfs binary");
        return;
    };
    let c_out = run(&cipfs_c, &["version"]);
    let c_first = c_out.lines().next().unwrap_or("");
    let r_out = run(&PathBuf::from(env!("CARGO_BIN_EXE_cipfs")), &["version"]);
    let r_first = r_out.lines().next().unwrap_or("");
    assert_eq!(r_first, c_first, "version first line");
}

#[test]
fn add_cid_aligned() {
    let Some(cipfs_c) = c_bin("c-ipfs") else {
        eprintln!("skip: no C c-ipfs binary");
        return;
    };
    let work = fresh("add");
    std::fs::create_dir_all(&work).unwrap();
    let file = work.join("payload.bin");
    let payload = b"alignment: same bytes, same CID, any implementation\n";
    std::fs::write(&file, payload).unwrap();

    // C: repo comes from IPFS_PATH; `ipfs add <file>` prints "added <cid> <name>".
    let c_repo = work.join("c-repo");
    run_env(&cipfs_c, &["init"], Some(&c_repo));
    let c_out = run_env(&cipfs_c, &["add", file.to_str().unwrap()], Some(&c_repo));
    let c_cid = c_out
        .split_whitespace()
        .find(|t| t.starts_with("Qm") || t.starts_with("bafy"))
        .expect("CID in C add output")
        .to_string();

    // Rust: same content through the FFI.
    let r_repo = work.join("r-repo");
    let rust_bin = PathBuf::from(env!("CARGO_BIN_EXE_cipfs"));
    run(&rust_bin, &["init", r_repo.to_str().unwrap()]);
    let r_out = run(
        &rust_bin,
        &["add", r_repo.to_str().unwrap(), file.to_str().unwrap()],
    );
    let r_cid = r_out.trim().to_string();

    assert_eq!(
        r_cid, c_cid,
        "content-addressed: identical bytes must give identical CIDs"
    );
    let _ = std::fs::remove_dir_all(&work);
}

#[test]
fn cgnostr_structure_aligned() {
    let Some(cg_c) = c_bin("c-gnostr") else {
        eprintln!("skip: no C c-gnostr binary");
        return;
    };
    let sec = "0000000000000000000000000000000000000000000000000000000000000001";
    let content = "alignment event";

    let c_out = run(&cg_c, &["--sec", sec, "--kind", "1", "--content", content]);
    let r_out = run(
        &PathBuf::from(env!("CARGO_BIN_EXE_cgnostr")),
        &["--sec", sec, "--kind", "1", "--content", content],
    );

    let c_ev = serde_json_like::parse(&c_out);
    let r_ev = serde_json_like::parse(&r_out);

    assert_eq!(r_ev.get("kind"), c_ev.get("kind"), "kind");
    assert_eq!(r_ev.get("pubkey"), c_ev.get("pubkey"), "pubkey");
    assert_eq!(r_ev.get("content"), c_ev.get("content"), "content");
    // created_at is stamped by each side; when they land in the same second
    // the ids must be byte-identical too.
    if c_ev.get("created_at") == r_ev.get("created_at") {
        assert_eq!(r_ev.get("id"), c_ev.get("id"), "id (same-second)");
    }
    // both signatures verify through the FFI verifier
    assert!(cipfs::nostr_event_verify(c_out.trim()).unwrap());
    assert!(cipfs::nostr_event_verify(r_out.trim()).unwrap());
}

/// Minimal JSON field extractor — keeps the crate dependency-free. Only
/// handles the flat string/number fields the tests compare.
mod serde_json_like {
    pub struct Event {
        fields: Vec<(String, String)>,
    }
    impl Event {
        pub fn get(&self, k: &str) -> &str {
            self.fields
                .iter()
                .find(|(n, _)| n == k)
                .map(|(_, v)| v.as_str())
                .unwrap_or("")
        }
    }
    pub fn parse(json: &str) -> Event {
        let mut fields = Vec::new();
        for key in ["id", "pubkey", "kind", "content", "created_at"] {
            let pat = format!("\"{key}\":");
            if let Some(pos) = json.find(&pat) {
                let rest = &json[pos + pat.len()..];
                let val = if let Some(stripped) = rest.strip_prefix('"') {
                    let end = stripped.find('"').unwrap_or(stripped.len());
                    stripped[..end].to_string()
                } else {
                    rest.chars()
                        .take_while(|c| c.is_ascii_digit() || *c == '-')
                        .collect()
                };
                fields.push((key.to_string(), val));
            }
        }
        Event { fields }
    }
}
