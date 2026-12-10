//! Raw FFI bindings to `libipfs.a` — the c-ipfs embed archive.
//!
//! Hand-written from `include/ipfs/ffi/ffi.h` (the authoritative surface);
//! `scripts/check_rust_bindings.sh` fails CI if any header function is
//! missing here. Ownership rules follow the header: `char*` returns are
//! freed with [`ipfs_ffi_free_string`], `uint8_t*` buffers with
//! [`ipfs_ffi_free_buffer`], except `ipfs_ffi_version`/`ipfs_ffi_last_error`
//! which return borrowed static strings.

#![allow(non_camel_case_types)]

use std::os::raw::{c_char, c_int, c_void};

pub type uint8_t = u8;
pub type uint64_t = u64;
pub type int64_t = i64;
pub type size_t = usize;

pub type ipfs_ffi_progress_cb =
    Option<unsafe extern "C" fn(imported: size_t, total: size_t, user_data: *mut c_void)>;

extern "C" {
    // Error handling — both return borrowed static strings, never freed.
    pub fn ipfs_ffi_last_error() -> *const c_char;
    pub fn ipfs_ffi_free_string(s: *mut c_char);
    pub fn ipfs_ffi_version() -> *const c_char;

    // Repo init
    pub fn ipfs_ffi_init_repo(repo_path: *const c_char) -> int64_t;
    pub fn ipfs_ffi_init_repo_networked(repo_path: *const c_char) -> int64_t;
    pub fn ipfs_ffi_init_repo_with_config(
        repo_path: *const c_char,
        config_json: *const c_char,
    ) -> int64_t;

    // Node lifecycle
    pub fn ipfs_ffi_node_start(repo_path: *const c_char, online: u8) -> uint64_t;
    pub fn ipfs_ffi_node_stop(handle: uint64_t) -> int64_t;

    // Node info
    pub fn ipfs_ffi_node_peer_id(handle: uint64_t) -> *mut c_char;
    pub fn ipfs_ffi_node_listening_addrs(handle: uint64_t) -> *mut c_char;
    pub fn ipfs_ffi_node_id(handle: uint64_t) -> *mut c_char;
    pub fn ipfs_ffi_node_api_addrs(handle: uint64_t) -> *mut c_char;

    // Swarm
    pub fn ipfs_ffi_node_connect(handle: uint64_t, addr: *const c_char) -> int64_t;
    pub fn ipfs_ffi_swarm_peers(handle: uint64_t) -> *mut c_char;

    // UnixFS
    pub fn ipfs_ffi_unixfs_add_bytes_with_progress(
        handle: uint64_t,
        data: *const uint8_t,
        length: size_t,
        cb: ipfs_ffi_progress_cb,
        user_data: *mut c_void,
    ) -> *mut c_char;
    pub fn ipfs_ffi_unixfs_add_bytes(
        handle: uint64_t,
        data: *const uint8_t,
        length: size_t,
    ) -> *mut c_char;
    pub fn ipfs_ffi_unixfs_cat(
        handle: uint64_t,
        cid_str: *const c_char,
        out: *mut *mut uint8_t,
        out_len: *mut size_t,
    ) -> int64_t;

    // Blocks
    pub fn ipfs_ffi_block_put(
        handle: uint64_t,
        data: *const uint8_t,
        length: size_t,
    ) -> *mut c_char;
    pub fn ipfs_ffi_block_get(
        handle: uint64_t,
        cid_str: *const c_char,
        out: *mut *mut uint8_t,
        out_len: *mut size_t,
    ) -> int64_t;
    pub fn ipfs_ffi_block_stat(handle: uint64_t, cid_str: *const c_char) -> int64_t;

    // Nostr
    pub fn ipfs_ffi_nostr_generate_key() -> *mut c_char;
    pub fn ipfs_ffi_nostr_get_public_key(sk: *const c_char) -> *mut c_char;
    pub fn ipfs_ffi_nostr_event_sign(
        sk: *const c_char,
        content: *const c_char,
        kind: c_int,
    ) -> *mut c_char;
    pub fn ipfs_ffi_nostr_event_verify(json_str: *const c_char) -> int64_t;
    /// Sign a note with a tags array ([["t","x"],["r","url"]]) attached.
    pub fn ipfs_ffi_nostr_note(
        sk: *const c_char,
        content: *const c_char,
        kind: c_int,
        tags_json: *const c_char,
    ) -> *mut c_char;
    /// Publish a signed event JSON to one relay (ws:// or wss://). 0 ok.
    pub fn ipfs_ffi_nostr_relay_publish(
        relay_url: *const c_char,
        signed_event_json: *const c_char,
    ) -> int64_t;
    /// nip-04 (4) / nip-44 (44) DM crypto; peer is the counterparty.
    pub fn ipfs_ffi_nostr_dm_encrypt(
        sk_hex: *const c_char,
        peer_hex: *const c_char,
        plaintext: *const c_char,
        kind: i64,
    ) -> *mut c_char;
    pub fn ipfs_ffi_nostr_dm_decrypt(
        sk_hex: *const c_char,
        peer_hex: *const c_char,
        payload: *const c_char,
        kind: i64,
    ) -> *mut c_char;
    /// Blocking REQ -> JSON array of events ("[]" if none), NULL on failure.
    pub fn ipfs_ffi_nostr_relay_query(
        relay_url: *const c_char,
        filter_json: *const c_char,
        timeout_secs: i64,
    ) -> *mut c_char;
    /// NIP-59 gift wrap: send -> signed wrap (1059) JSON; recv -> rumor JSON.
    pub fn ipfs_ffi_nostr_giftwrap_send(
        sk_hex: *const c_char,
        to_hex: *const c_char,
        text: *const c_char,
    ) -> *mut c_char;
    pub fn ipfs_ffi_nostr_giftwrap_recv(
        sk_hex: *const c_char,
        wrap_json: *const c_char,
    ) -> *mut c_char;

    // Git
    pub fn ipfs_ffi_git_clone(url: *const c_char, path: *const c_char, bare: u8) -> int64_t;
    pub fn ipfs_ffi_git_open(path: *const c_char) -> uint64_t;
    pub fn ipfs_ffi_git_repo_head(handle: uint64_t) -> *mut c_char;
    pub fn ipfs_ffi_git_repo_free(handle: uint64_t) -> int64_t;
    pub fn ipfs_ffi_git_init(path: *const c_char, bare: u8) -> int64_t;

    // libp2p host
    pub fn ipfs_ffi_libp2p_host_new() -> uint64_t;
    pub fn ipfs_ffi_libp2p_host_close(handle: uint64_t) -> int64_t;
    pub fn ipfs_ffi_libp2p_host_peer_id(handle: uint64_t) -> *mut c_char;
    pub fn ipfs_ffi_libp2p_host_listening_addrs(handle: uint64_t) -> *mut c_char;
    pub fn ipfs_ffi_libp2p_host_connect(handle: uint64_t, addr: *const c_char) -> int64_t;

    // Pubsub (wire-routed gossipsub between FFI in-process nodes)
    pub fn ipfs_ffi_pubsub_publish(
        handle: uint64_t,
        topic: *const c_char,
        data: *const uint8_t,
        length: size_t,
    ) -> int64_t;
    pub fn ipfs_ffi_pubsub_subscribe(handle: uint64_t, topic: *const c_char) -> uint64_t;
    /// 1 = message (*out via free_buffer, *from_out via free_string or NULL),
    /// 0 = timeout, -1 = error (including after unsubscribe).
    pub fn ipfs_ffi_pubsub_next(
        sub_handle: uint64_t,
        timeout_ms: int64_t,
        out: *mut *mut uint8_t,
        out_len: *mut size_t,
        from_out: *mut *mut c_char,
    ) -> int64_t;
    pub fn ipfs_ffi_pubsub_unsubscribe(sub_handle: uint64_t) -> int64_t;
    pub fn ipfs_ffi_pubsub_peers(handle: uint64_t, topic: *const c_char) -> *mut c_char;
    pub fn ipfs_ffi_pubsub_ls(handle: uint64_t) -> *mut c_char;

    // Serving — loopback-only unless IPFS_FFI_ALLOW_NON_LOOPBACK_API is set.
    pub fn ipfs_ffi_node_start_api(handle: uint64_t, multiaddr: *const c_char) -> *mut c_char;
    pub fn ipfs_ffi_node_start_gateway(handle: uint64_t, multiaddr: *const c_char) -> *mut c_char;
    pub fn ipfs_ffi_node_add_static(
        handle: uint64_t,
        prefix: *const c_char,
        dir: *const c_char,
    ) -> int64_t;

    // Logs (process-global ring)
    pub fn ipfs_ffi_get_logs() -> *mut c_char;
    pub fn ipfs_ffi_bw_totals(total_in: *mut u64, total_out: *mut u64) -> i32;

    // Generic command dispatch (argv WITHOUT the leading "ipfs" token)
    pub fn ipfs_ffi_run_command_on_node(
        repo_path: *const c_char,
        handle: uint64_t,
        argc: c_int,
        argv: *const *const c_char,
    ) -> *mut c_char;

    // Buffers
    pub fn ipfs_ffi_free_buffer(buf: *mut uint8_t);
}
