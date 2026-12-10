//! Deterministic demo data for `cipfs-tui --demo` and `--screenshot`.
//!
//! Screenshots and UI development should not depend on live swarm peers or
//! relay traffic; this fixture exercises every widget (populated peer list,
//! multiple pubsub topics, mixed-severity logs, non-zero wire counters).

use super::{App, Client, Message};

#[derive(Default)]
pub struct DemoClient;

impl Client for DemoClient {
    fn node_info(&self) -> Vec<String> {
        vec![
            format!("version: {}", crate::version()),
            "peer id: 12D3KooWDemo7f3kQp9vN2mL8xR4tY6uI1oP5aS0dF2gH4jK".into(),
            "mode: online".into(),
            "repo: /var/lib/cipfs".into(),
            String::new(),
            "addrs: /ip4/0.0.0.0/tcp/4001 /ip4/0.0.0.0/udp/4001/quic-v1 /ip4/127.0.0.1/tcp/5001"
                .into(),
            "relay: ws://0.0.0.0:7777 (NIPs: 1, 11, 15, 20, 50)".into(),
        ]
    }

    fn peers(&self) -> Vec<String> {
        vec![
            "12D3KooWRelaySyd1 /ip4/209.38.92.146/tcp/4001 (kubo/0.43.0)".into(),
            "12D3KooWPoolM1 /ip4/192.168.1.75/tcp/41001 (c-ipfs/0.4)".into(),
            "12D3KooWHeliaJs /ip4/192.168.1.72/tcp/51001/wss (helia/5.x)".into(),
            "12D3KooWRustOracle /ip4/10.0.0.4/tcp/4001 (rust-libp2p/0.54)".into(),
        ]
    }

    fn topics(&self) -> Vec<String> {
        vec![
            "cipfs-tui".into(),
            "ipfs/nostr/relay".into(),
            "blossom/announce".into(),
            "cipfs/watch".into(),
        ]
    }

    fn poll_logs(&self) -> Vec<String> {
        vec![
            "[INFO] [boot] repo version 18 (Kubo-compatible)".into(),
            "[INFO] [v2_listen] listening on /ip4/0.0.0.0/tcp/4001".into(),
            "[INFO] [identify] peer 12D3KooWRelaySyd1 protocol /meshsub/1.1.0".into(),
            "[DEBUG] [yamux] window update stream=4 delta=262144".into(),
            "[INFO] [bitswap_network] want cid QmYwAPJzv5CZsnA625s3Xf2nem2WfP9".into(),
            "[WARN] [dht_serve] provider record expiring in 120s".into(),
            "[INFO] [nostr_relay] NIP-50 search index ready (1842 events)".into(),
            "[Error][v2_listen] Noise responder handshake failed on inbound stream".into(),
        ]
    }

    fn bw_totals(&self) -> (u64, u64) {
        (1_572_864, 3_145_728)
    }
}

/// Build an `App` populated from `DemoClient` with sample pubsub traffic.
pub fn demo_app() -> App {
    let client = DemoClient;
    let mut app = App::new(client.node_info());
    app.on_tick(&client);
    for (from, data) in [
        ("12D3KooWRelaySyd1", "relay sync converged: have=0 need=0"),
        (
            "12D3KooWPoolM1",
            "pin added QmYwAPJzv5CZsnA625s3Xf2nem2WfP9",
        ),
        (
            "12D3KooWHeliaJs",
            "blossom blob mirrored sha256:9f86d081884c",
        ),
        ("self", "hello from cipfs-tui --demo"),
    ] {
        app.push_message(&Message {
            from: from.into(),
            data: data.into(),
        });
    }
    app
}
