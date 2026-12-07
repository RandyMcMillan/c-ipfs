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
