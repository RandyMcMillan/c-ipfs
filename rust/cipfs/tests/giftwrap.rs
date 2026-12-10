//! NIP-59 gift wrap round-trip (pool item 7) — no relay involved.
//! Run: cargo test -p cipfs --test giftwrap

#[test]
fn giftwrap_roundtrip() {
    // deterministic keys (test-only, never real funds/identity)
    let alice = "11".repeat(32);
    let bob = "22".repeat(32);
    let bob_pub = cipfs::nostr_get_public_key(&bob).expect("bob pubkey");

    let wrap = cipfs::nostr_giftwrap_send(&alice, &bob_pub, "hello giftwrap")
        .expect("giftwrap send");
    assert!(wrap.contains("\"kind\":1059"), "wrap is kind 1059: {wrap}");

    let rumor = cipfs::nostr_giftwrap_recv(&bob, &wrap).expect("giftwrap recv");
    assert!(rumor.contains("hello giftwrap"), "rumor carries the text: {rumor}");
    assert!(rumor.contains("\"kind\":14"), "rumor is the kind-14 chat: {rumor}");

    // the wrap must be opaque to a third party
    let carol = "33".repeat(32);
    assert!(
        cipfs::nostr_giftwrap_recv(&carol, &wrap).is_err(),
        "wrong receiver cannot unwrap"
    );
}
