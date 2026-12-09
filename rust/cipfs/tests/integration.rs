//! Integration tests against the real libipfs.a — the "well tested" bar for
//! the gnostr-pool migration. The two-node pubsub roundtrip mirrors their
//! ffi_mesh gate: two in-process nodes, wire-connected over loopback,
//! message delivered exactly once with correct attribution.

use std::path::PathBuf;
use std::time::{Duration, Instant};

fn fresh_repo(tag: &str) -> PathBuf {
    let p = std::env::temp_dir().join(format!(
        "cipfs-test-{}-{}-{}",
        tag,
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_nanos()
    ));
    let _ = std::fs::remove_dir_all(&p);
    p
}

/// Isolated config in the pool's recipe shape: no bootstrap churn, explicit
/// ports (pid-derived to avoid collisions across concurrent test runs).
fn node_config(base_port: u16) -> String {
    let b = base_port + (std::process::id() % 1000) as u16;
    format!(
        r#"{{"Bootstrap":[],"Pubsub":{{"Enabled":true}},"Addresses":{{"Swarm":["/ip4/127.0.0.1/tcp/{b}"],"API":"/ip4/127.0.0.1/tcp/{}","Gateway":"/ip4/127.0.0.1/tcp/{}"}}}}"#,
        b + 100,
        b + 200
    )
}

#[test]
fn version_nonempty() {
    let v = cipfs::version();
    assert!(!v.is_empty());
    assert!(v.chars().next().unwrap().is_ascii_digit(), "version: {v}");
}

#[test]
fn init_start_stop_offline() {
    let repo = fresh_repo("offline");
    cipfs::init_repo(&repo).unwrap();
    let node = cipfs::Node::start(&repo, false).unwrap();
    let id = node.peer_id().unwrap();
    assert!(
        id.starts_with("Qm") || id.starts_with("12D3"),
        "peer id: {id}"
    );
    node.stop().unwrap();
    let _ = std::fs::remove_dir_all(&repo);
}

#[test]
fn add_cat_roundtrip() {
    let repo = fresh_repo("cat");
    cipfs::init_repo(&repo).unwrap();
    let node = cipfs::Node::start(&repo, false).unwrap();
    let payload = b"cipfs crate add/cat roundtrip".to_vec();
    let cid = node.add_bytes(&payload).unwrap();
    assert!(
        cid.starts_with("Qm") || cid.starts_with("bafy"),
        "cid: {cid}"
    );
    let back = node.cat(&cid).unwrap();
    assert_eq!(back, payload);
    node.stop().unwrap();
    let _ = std::fs::remove_dir_all(&repo);
}

#[test]
fn run_command_version() {
    let repo = fresh_repo("cmd");
    cipfs::init_repo(&repo).unwrap();
    let node = cipfs::Node::start(&repo, false).unwrap();
    let out = node.run_command(&repo, &["version"]).unwrap();
    assert!(
        out.contains(cipfs::version()) || out.contains("0.3"),
        "out: {out}"
    );
    node.stop().unwrap();
    let _ = std::fs::remove_dir_all(&repo);
}

#[test]
fn start_api_ephemeral() {
    let repo = fresh_repo("api");
    cipfs::init_repo(&repo).unwrap();
    let node = cipfs::Node::start(&repo, false).unwrap();
    let addr = node.start_api(Some("/ip4/127.0.0.1/tcp/0")).unwrap();
    assert!(addr.contains("/tcp/"), "api addr: {addr}");
    assert!(!addr.ends_with("/tcp/0"), "should be a bound port: {addr}");
    node.stop().unwrap();
    let _ = std::fs::remove_dir_all(&repo);
}

/// The pool's core scenario: two in-process nodes, wire-connected over
/// loopback, one pubsub message delivered exactly once with attribution.
#[test]
fn two_node_pubsub_roundtrip() {
    let repo_a = fresh_repo("mesh-a");
    let repo_b = fresh_repo("mesh-b");
    cipfs::init_repo_with_config(&repo_a, Some(&node_config(46100))).unwrap();
    cipfs::init_repo_with_config(&repo_b, Some(&node_config(46200))).unwrap();

    let a = cipfs::Node::start(&repo_a, true).unwrap();
    let b = cipfs::Node::start(&repo_b, true).unwrap();
    let a_id = a.peer_id().unwrap();
    let b_id = b.peer_id().unwrap();
    assert_ne!(a_id, b_id);

    // dial B -> A using A's first loopback swarm addr + /p2p/<id>
    let addrs = a.listening_addrs().unwrap();
    let base = addrs
        .split('"')
        .find(|s| s.starts_with("/ip4/127.0.0.1/tcp/"))
        .expect("loopback swarm addr");
    let dial = format!("{base}/p2p/{a_id}");
    b.connect(&dial).unwrap();

    let sub = b.subscribe("cipfs-crate-test").unwrap();

    // mesh settle: publish with retries until it lands (announce cadence)
    let payload = b"crate mesh hello".to_vec();
    let deadline = Instant::now() + Duration::from_secs(30);
    let mut got = None;
    while Instant::now() < deadline {
        a.publish("cipfs-crate-test", &payload).unwrap();
        if let Some(m) = sub.next(3000).unwrap() {
            got = Some(m);
            break;
        }
    }
    let msg = got.expect("message delivered within 30s");
    assert_eq!(msg.data, payload);
    assert_eq!(msg.from.as_deref(), Some(a_id.as_str()), "attribution");

    // exactly once: no duplicate within a short window
    assert!(sub.next(2000).unwrap().is_none(), "duplicate delivery");

    drop(sub);
    a.stop().unwrap();
    b.stop().unwrap();
    let _ = std::fs::remove_dir_all(&repo_a);
    let _ = std::fs::remove_dir_all(&repo_b);
}
