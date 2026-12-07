//! Third-implementation oracle: the `nostr` crate (rust-nostr — the same
//! pin the gnostr ecosystem builds on) validates our FFI's nostr surface,
//! and vice versa. Hermetic — no relays, no nak, no network.

use nostr::prelude::*;

const SEC: &str = "0000000000000000000000000000000000000000000000000000000000000001";

/// Events our FFI signs must parse AND cryptographically verify under
/// rust-nostr — id derivation, pubkey, and BIP340 signature all agree.
#[test]
fn ffi_signed_events_verify_under_rust_nostr() {
    for (kind, content) in [
        (1, "oracle check: kind 1"),
        (30023, "oracle check: long-form"),
        (1064, "oracle check: ipfs content kind"),
    ] {
        let json = cipfs::nostr_event_sign(SEC, content, kind).unwrap();
        let event = nostr::Event::from_json(&json)
            .unwrap_or_else(|e| panic!("rust-nostr could not parse our kind-{kind} event: {e}"));
        event
            .verify()
            .unwrap_or_else(|e| panic!("rust-nostr rejected our kind-{kind} signature: {e}"));
        assert_eq!(event.content, content);
        assert_eq!(event.kind.as_u16() as i32, kind);
    }
}

/// Events rust-nostr signs must verify through our FFI — the reverse
/// direction, proving the verifier is not just self-consistent.
#[test]
fn rust_nostr_signed_events_verify_under_ffi() {
    let keys = nostr::Keys::parse(SEC).unwrap();
    for (kind, content) in [(1u16, "reverse oracle"), (1617, "patch-shaped")] {
        let event = nostr::EventBuilder::new(nostr::Kind::from(kind), content)
            .sign_with_keys(&keys)
            .unwrap();
        let json = event.as_json();
        let ok = cipfs::nostr_event_verify(&json)
            .unwrap_or_else(|e| panic!("FFI errored on rust-nostr kind-{kind} event: {e}"));
        assert!(ok, "FFI rejected rust-nostr kind-{kind} signature");
    }
}

/// Pubkey derivation agrees across implementations.
#[test]
fn pubkey_derivation_agrees() {
    let keys = nostr::Keys::parse(SEC).unwrap();
    let theirs = keys.public_key().to_hex();
    let ours = cipfs::nostr_get_public_key(SEC).unwrap();
    assert_eq!(ours, theirs);
}

/// Tampered events must fail BOTH verifiers.
#[test]
fn tampered_events_rejected_by_both() {
    let json = cipfs::nostr_event_sign(SEC, "original", 1).unwrap();
    let tampered = json.replace("original", "tampered!");
    assert!(
        !cipfs::nostr_event_verify(&tampered).unwrap_or(false),
        "FFI accepted a tampered event"
    );
    let parsed = nostr::Event::from_json(&tampered);
    match parsed {
        Ok(ev) => assert!(ev.verify().is_err(), "rust-nostr accepted a tampered event"),
        Err(_) => {} // rejecting at parse is also a pass
    }
}
