//! BUD-protocol oracle: blossom-rs's async client (0.6 — full BUD-01 +
//! BIP-340 auth) drives OUR core/blossom.c endpoints through the FFI
//! gateway. Hermetic third-implementation coverage of the Blossom surface:
//! PUT /upload, GET /<sha256>, HEAD (exists), DELETE, with kind-24242
//! auth on the write paths.

use blossom_rs::auth::Signer;
use blossom_rs::client::BlossomClient;
use std::time::Duration;

const SEC: &str = "0000000000000000000000000000000000000000000000000000000000000001";

fn fresh_repo(tag: &str) -> std::path::PathBuf {
    let p = std::env::temp_dir().join(format!(
        "cipfs-bud-{tag}-{}-{}",
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_nanos()
    ));
    let _ = std::fs::remove_dir_all(&p);
    p
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn blossom_client_against_c_bud_server() {
    let _ = tracing_subscriber::fmt()
        .with_env_filter(
            tracing_subscriber::EnvFilter::try_from_default_env()
                .unwrap_or_else(|_| "blossom_rs=debug".into()),
        )
        .try_init();
    // cipfs node with an ephemeral gateway (blossom is gateway-served)
    let repo = fresh_repo("node");
    cipfs::init_repo(&repo).unwrap();
    let node = cipfs::Node::start(&repo, false).unwrap();
    let gw = node
        .start_gateway(Some("/ip4/127.0.0.1/tcp/0"))
        .expect("gateway on ephemeral port");
    let port: u16 = gw
        .rsplit("/tcp/")
        .next()
        .and_then(|p| p.parse().ok())
        .unwrap_or_else(|| panic!("port from gateway multiaddr: {gw}"));
    let url = format!("http://127.0.0.1:{port}");

    let signer = Signer::from_secret_hex(SEC).unwrap();
    let client = BlossomClient::new(vec![url.clone()], signer);

    let payload = b"bud oracle: same sha256, any implementation".to_vec();

    // upload -> descriptor with the content's sha256
    let desc = client
        .upload(&payload, "application/octet-stream")
        .await
        .unwrap_or_else(|e| panic!("BUD upload against our server failed: {e}"));
    assert_eq!(desc.sha256.len(), 64, "descriptor sha256: {}", desc.sha256);

    // exists (HEAD)
    let have = client
        .exists(&desc.sha256)
        .await
        .unwrap_or_else(|e| panic!("BUD exists failed: {e}"));
    assert!(have, "server should have the blob after upload");

    // download (GET /<sha256>) roundtrips the bytes
    let back = client
        .download(&desc.sha256)
        .await
        .unwrap_or_else(|e| panic!("BUD download failed: {e}"));
    assert_eq!(back, payload, "downloaded bytes differ");

    // delete (DELETE /<sha256>) then exists goes false
    let deleted = client
        .delete(&desc.sha256)
        .await
        .unwrap_or_else(|e| panic!("BUD delete failed: {e}"));
    assert!(deleted, "delete should succeed");
    let still = client.exists(&desc.sha256).await.unwrap_or(true);
    assert!(!still, "blob should be gone after delete");

    let _ = node.stop();
    let _ = std::fs::remove_dir_all(&repo);
    let _ = Duration::from_secs(0);
}

/* ---- phase 1-3 additions: ops endpoints, strict binding, mirror guards ---- */

use blossom_rs::auth::{auth_header_value, build_blossom_auth_with_extra_tags};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::TcpStream;

/// minimal HTTP/1.1 request over a raw socket (no new deps)
async fn raw_http(
    port: u16,
    method: &str,
    path: &str,
    headers: &[(&str, &str)],
    body: &[u8],
) -> (u16, String) {
    let mut s = TcpStream::connect(("127.0.0.1", port))
        .await
        .expect("connect gateway");
    let mut req = format!(
        "{} {} HTTP/1.1\r\nHost: 127.0.0.1:{}\r\nConnection: close\r\nContent-Length: {}\r\n",
        method,
        path,
        port,
        body.len()
    );
    for (k, v) in headers {
        req.push_str(&format!("{k}: {v}\r\n"));
    }
    req.push_str("\r\n");
    s.write_all(req.as_bytes()).await.unwrap();
    s.write_all(body).await.unwrap();
    let mut resp = Vec::new();
    s.read_to_end(&mut resp).await.unwrap();
    let text = String::from_utf8_lossy(&resp).into_owned();
    let status: u16 = text
        .split_whitespace()
        .nth(1)
        .and_then(|c| c.parse().ok())
        .unwrap_or(0);
    let body_out = text.split("\r\n\r\n").nth(1).unwrap_or("").to_string();
    (status, body_out)
}

async fn gateway_node() -> (std::path::PathBuf, cipfs::Node, u16, String) {
    let repo = fresh_repo("ops");
    cipfs::init_repo(&repo).unwrap();
    let node = cipfs::Node::start(&repo, false).unwrap();
    let gw = node
        .start_gateway(Some("/ip4/127.0.0.1/tcp/0"))
        .expect("gateway on ephemeral port");
    let port: u16 = gw
        .rsplit("/tcp/")
        .next()
        .and_then(|p| p.parse().ok())
        .unwrap_or_else(|| panic!("port from gateway multiaddr: {gw}"));
    let url = format!("http://127.0.0.1:{port}");
    (repo, node, port, url)
}

fn mirror_auth(url: &str, server: &str, method: &str, verb: &str, sha: Option<&str>) -> String {
    let signer = Signer::from_secret_hex(SEC).unwrap();
    let ev = build_blossom_auth_with_extra_tags(
        &signer,
        verb,
        sha,
        Some(server),
        "c-ipfs oracle",
        &[
            vec!["u".to_string(), url.to_string()],
            vec!["method".to_string(), method.to_string()],
        ],
    );
    auth_header_value(&ev)
}

#[tokio::test(flavor = "multi_thread", worker_threads = 2)]
async fn blossom_ops_and_mirror_guards() {
    let (repo, node, port, url) = gateway_node().await;
    let base = url.clone();

    // BUD-06 upload-requirements shape (max_size/allowed_types/require_auth)
    let (code, body) = raw_http(port, "GET", "/upload-requirements", &[], b"").await;
    assert_eq!(code, 200, "upload-requirements status");
    assert!(body.contains("\"max_size\":67108864"), "max_size: {body}");
    assert!(
        body.contains("\"allowed_types\":[]"),
        "allowed_types: {body}"
    );
    assert!(
        body.contains("\"require_auth\":true"),
        "require_auth: {body}"
    );

    // /health -> 200, /status -> blob stats keys
    let (code, _) = raw_http(port, "GET", "/health", &[], b"").await;
    assert_eq!(code, 200, "health status");
    let (code, body) = raw_http(port, "GET", "/status", &[], b"").await;
    assert_eq!(code, 200, "status status");
    for key in [
        "\"blobs\":",
        "\"total_bytes\":",
        "\"uploads\":",
        "\"users\":",
    ] {
        assert!(body.contains(key), "status missing {key}: {body}");
    }

    // strict binding: upload with an x tag for the WRONG digest -> 401
    let payload = b"strict-binding probe".to_vec();
    let wrong_sha = "0".repeat(64);
    let auth = mirror_auth(
        &format!("{base}/upload"),
        &base,
        "PUT",
        "upload",
        Some(&wrong_sha),
    );
    let (code, _) = raw_http(
        port,
        "PUT",
        "/upload",
        &[
            ("Authorization", &auth),
            ("Content-Type", "application/octet-stream"),
        ],
        &payload,
    )
    .await;
    assert_eq!(code, 401, "wrong-x upload must 401 (strict binding)");

    // mirror guards: valid auth, disallowed destinations -> 400
    let cases = [
        ("http://127.0.0.1:9/x.bin", "loopback"),
        ("http://user:pass@203.0.113.7/x.bin", "userinfo"),
        ("ftp://203.0.113.7/x.bin", "scheme"),
        ("http://192.168.1.1/x.bin", "private range"),
    ];
    for (target, label) in cases {
        let auth = mirror_auth(&format!("{base}/mirror"), &base, "PUT", "mirror", None);
        let req_body = format!("{{\"url\":\"{target}\"}}");
        let (code, body) = raw_http(
            port,
            "PUT",
            "/mirror",
            &[("Authorization", &auth)],
            req_body.as_bytes(),
        )
        .await;
        assert_eq!(code, 400, "mirror {label} must 400: {body}");
    }

    // mirror without auth -> 401
    let (code, _) = raw_http(
        port,
        "PUT",
        "/mirror",
        &[],
        b"{\"url\":\"http://203.0.113.7/x\"}",
    )
    .await;
    assert_eq!(code, 401, "unauthenticated mirror must 401");

    // positive round-trip requires a non-blocked origin; every local address
    // is in the SSRF blocklist by design (same for blossom-rs itself)
    if let Ok(origin) = std::env::var("CIPFS_MIRROR_ORIGIN_URL") {
        let auth = mirror_auth(&format!("{base}/mirror"), &base, "PUT", "mirror", None);
        let req_body = format!("{{\"url\":\"{origin}\"}}");
        let (code, body) = raw_http(
            port,
            "PUT",
            "/mirror",
            &[("Authorization", &auth)],
            req_body.as_bytes(),
        )
        .await;
        assert_eq!(code, 200, "mirror round-trip: {body}");
        let sha: String = body
            .split("\"sha256\":\"")
            .nth(1)
            .and_then(|r| r.split('"').next())
            .map(|s| s.to_string())
            .expect("descriptor sha256");
        let (code, _) = raw_http(port, "GET", &format!("/{sha}"), &[], b"").await;
        assert_eq!(code, 200, "mirrored blob GET");
    }

    let _ = node.stop();
    let _ = std::fs::remove_dir_all(&repo);
}
