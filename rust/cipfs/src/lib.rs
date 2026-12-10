//! Safe Rust API over `libipfs.a` — embed a c-ipfs node in-process.
//!
//! ```no_run
//! let repo = std::env::temp_dir().join("my-node");
//! cipfs::init_repo_with_config(&repo, Some(
//!     r#"{"Bootstrap":[],"Addresses":{"Swarm":["/ip4/127.0.0.1/tcp/0"]}}"#,
//! )).unwrap();
//! let node = cipfs::Node::start(&repo, true).unwrap();
//! println!("peer: {}", node.peer_id().unwrap());
//! # node.stop().unwrap();
//! ```
//!
//! Ownership: every string/buffer the C side returns is copied and freed
//! here; `Node`/`Subscription` release their handles on `Drop`.
//!
//! Return conventions in the C FFI (kubo-FFI style): int64_t results are
//! 0 = success / -1 = error, EXCEPT `pubsub_next` (1 message / 0 timeout /
//! -1 error), `nostr_event_verify` (1 valid / 0 invalid / -1 error), and
//! handle-returning starts (nonzero handle / 0 error). This crate maps all
//! of them to `Result`.

use std::ffi::{CStr, CString};
use std::fmt;
use std::path::{Path, PathBuf};

use cipfs_sys as sys;

/// Error carrying `ipfs_ffi_last_error()` at the failure point.
#[derive(Debug, Clone)]
pub struct Error(pub String);

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "c-ipfs: {}", self.0)
    }
}
impl std::error::Error for Error {}

pub type Result<T> = std::result::Result<T, Error>;

fn last_error() -> Error {
    unsafe {
        let p = sys::ipfs_ffi_last_error();
        if p.is_null() {
            Error("unknown error".into())
        } else {
            Error(CStr::from_ptr(p).to_string_lossy().into_owned())
        }
    }
}

fn cstr_opt(s: Option<&str>) -> Option<CString> {
    s.map(|s| CString::new(s).expect("interior NUL"))
}

fn cstr(s: &str) -> Result<CString> {
    CString::new(s).map_err(|_| Error("interior NUL in string".into()))
}

/// Copy + free a `char*` the C side allocated (NULL -> error).
unsafe fn take_string(p: *mut std::os::raw::c_char) -> Result<String> {
    if p.is_null() {
        return Err(last_error());
    }
    let s = CStr::from_ptr(p).to_string_lossy().into_owned();
    sys::ipfs_ffi_free_string(p);
    Ok(s)
}

/// Copy + free a `uint8_t*` buffer the C side allocated.
unsafe fn take_buffer(p: *mut u8, len: usize) -> Vec<u8> {
    let v = if p.is_null() || len == 0 {
        Vec::new()
    } else {
        std::slice::from_raw_parts(p, len).to_vec()
    };
    if !p.is_null() {
        sys::ipfs_ffi_free_buffer(p);
    }
    v
}

/// The c-ipfs version string (borrowed static from the library).
pub fn version() -> &'static str {
    unsafe {
        CStr::from_ptr(sys::ipfs_ffi_version())
            .to_str()
            .unwrap_or("?")
    }
}

/// Initialize a repo at `path` (kubo `init` equivalent).
/// Resolve a repo path to a clean absolute path (resolving `..`, `.`,
/// trailing slashes, and symlinks) so the C engine and `repo.lock` always
/// see one canonical location. With `create`, missing parents are created
/// first (Kubo `init <nested/path>` behavior).
pub fn canonical_repo_path(path: &Path, create: bool) -> Result<PathBuf> {
    if create {
        std::fs::create_dir_all(path)
            .map_err(|e| Error(format!("create repo dir {}: {e}", path.display())))?;
    }
    std::fs::canonicalize(path)
        .map_err(|e| Error(format!("resolve repo path {}: {e}", path.display())))
}

pub fn init_repo(path: &Path) -> Result<()> {
    let resolved = canonical_repo_path(path, true)?;
    let p = cstr(&resolved.to_string_lossy())?;
    if unsafe { sys::ipfs_ffi_init_repo(p.as_ptr()) } == 0 {
        Ok(())
    } else {
        Err(last_error())
    }
}

/// Initialize a repo, then apply config overrides from a JSON object.
/// Honored keys: `Addresses.API`, `Addresses.Swarm` (strings), `Bootstrap`
/// (array of multiaddr strings). Identity is never overwritten. Kubo's FFI
/// also gates pubsub on `"Pubsub":{"Enabled":true}` here; ours does not,
/// but the key is harmless to include for compatibility.
pub fn init_repo_with_config(path: &Path, config_json: Option<&str>) -> Result<()> {
    let resolved = canonical_repo_path(path, true)?;
    let p = cstr(&resolved.to_string_lossy())?;
    let cfg = cstr_opt(config_json);
    let rc = unsafe {
        sys::ipfs_ffi_init_repo_with_config(
            p.as_ptr(),
            cfg.as_ref().map_or(std::ptr::null(), |c| c.as_ptr()),
        )
    };
    if rc == 0 {
        Ok(())
    } else {
        Err(last_error())
    }
}

/// Generate a nostr keypair; returns the secret key hex.
pub fn nostr_generate_key() -> Result<String> {
    unsafe { take_string(sys::ipfs_ffi_nostr_generate_key()) }
}

/// Derive the x-only public key hex for a secret key hex.
pub fn nostr_get_public_key(sk: &str) -> Result<String> {
    let k = cstr(sk)?;
    unsafe { take_string(sys::ipfs_ffi_nostr_get_public_key(k.as_ptr())) }
}

/// Sign a nostr event; returns the signed event JSON. created_at is
/// stamped by the library (the FFI exposes no override — byte-identical
/// ids against the C c-gnostr are only expected within the same second).
pub fn nostr_event_sign(sk: &str, content: &str, kind: i32) -> Result<String> {
    let k = cstr(sk)?;
    let c = cstr(content)?;
    unsafe { take_string(sys::ipfs_ffi_nostr_event_sign(k.as_ptr(), c.as_ptr(), kind)) }
}

/// Verify a signed event JSON: Ok(true) valid, Ok(false) invalid.
pub fn nostr_event_verify(json: &str) -> Result<bool> {
    let j = cstr(json)?;
    match unsafe { sys::ipfs_ffi_nostr_event_verify(j.as_ptr()) } {
        1 => Ok(true),
        0 => Ok(false),
        _ => Err(last_error()),
    }
}

/// Sign a note with tags attached. `tags` is the nostr tags array form
/// (each entry `&["k", "v", ...]`); pass an empty slice for no tags.
/// Returns the signed event JSON (printed and published by the CLI).
pub fn nostr_note(sk: &str, content: &str, kind: i32, tags: &[Vec<String>]) -> Result<String> {
    let k = cstr(sk)?;
    let c = cstr(content)?;
    let t = cstr(&stringify_tags(tags))?;
    unsafe { take_string(sys::ipfs_ffi_nostr_note(k.as_ptr(), c.as_ptr(), kind, t.as_ptr())) }
}

/// Minimal JSON string escaping for tag values (URLs, topic names).
fn json_escape(s: &str) -> String {
    let mut out = String::with_capacity(s.len() + 2);
    for ch in s.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            c if (c as u32) < 0x20 => out.push_str(&format!("\\u{:04x}", c as u32)),
            c => out.push(c),
        }
    }
    out
}

/// Serialize the tags array to JSON: `[["t","x"],["r","url"]]`.
fn stringify_tags(tags: &[Vec<String>]) -> String {
    let inner: Vec<String> = tags
        .iter()
        .map(|t| {
            format!(
                "[{}]",
                t.iter()
                    .map(|v| format!("\"{}\"", json_escape(v)))
                    .collect::<Vec<_>>()
                    .join(",")
            )
        })
        .collect();
    format!("[{}]", inner.join(","))
}

/// Publish a signed event JSON to one relay ("ws://h:p" / "wss://h:p").
pub fn nostr_publish(relay: &str, signed_event_json: &str) -> Result<()> {
    let r = cstr(relay)?;
    let e = cstr(signed_event_json)?;
    match unsafe { sys::ipfs_ffi_nostr_relay_publish(r.as_ptr(), e.as_ptr()) } {
        0 => Ok(()),
        _ => Err(last_error()),
    }
}

/// nip-04 (kind 4) / nip-44 (kind 44) DM encrypt; `peer` is the receiver.
pub fn nostr_dm_encrypt(sk: &str, peer: &str, plaintext: &str, kind: i64) -> Result<String> {
    let k = cstr(sk)?;
    let p = cstr(peer)?;
    let t = cstr(plaintext)?;
    unsafe { take_string(sys::ipfs_ffi_nostr_dm_encrypt(k.as_ptr(), p.as_ptr(), t.as_ptr(), kind)) }
}

/// DM decrypt; `peer` is the sender. Plaintext cap ~60000 bytes.
pub fn nostr_dm_decrypt(sk: &str, peer: &str, payload: &str, kind: i64) -> Result<String> {
    let k = cstr(sk)?;
    let p = cstr(peer)?;
    let t = cstr(payload)?;
    unsafe { take_string(sys::ipfs_ffi_nostr_dm_decrypt(k.as_ptr(), p.as_ptr(), t.as_ptr(), kind)) }
}

/// Blocking REQ: returns the JSON array of event JSONs the relay serves.
pub fn nostr_relay_query(relay: &str, filter_json: &str) -> Result<String> {
    let r = cstr(relay)?;
    let f = cstr(filter_json)?;
    unsafe { take_string(sys::ipfs_ffi_nostr_relay_query(r.as_ptr(), f.as_ptr(), 0)) }
}

/// NIP-59 gift wrap send: text -> kind-14 rumor -> seal -> signed wrap
/// (kind 1059) event JSON, ready to publish.
pub fn nostr_giftwrap_send(sk: &str, to: &str, text: &str) -> Result<String> {
    let k = cstr(sk)?;
    let p = cstr(to)?;
    let t = cstr(text)?;
    unsafe { take_string(sys::ipfs_ffi_nostr_giftwrap_send(k.as_ptr(), p.as_ptr(), t.as_ptr())) }
}

/// NIP-59 gift wrap recv: wrap JSON -> rumor JSON (kind 14 chat).
pub fn nostr_giftwrap_recv(sk: &str, wrap_json: &str) -> Result<String> {
    let k = cstr(sk)?;
    let w = cstr(wrap_json)?;
    unsafe { take_string(sys::ipfs_ffi_nostr_giftwrap_recv(k.as_ptr(), w.as_ptr())) }
}

/// Drain the process-global log ring (malloc'd C side, copied here).
pub fn get_logs() -> String {
    unsafe { take_string(sys::ipfs_ffi_get_logs()).unwrap_or_default() }
}

/// Process-global v2 wire counters (yamux payload bytes in/out, cumulative
/// since process start). Same totals for every in-process node (#42c).
pub fn bw_totals() -> (u64, u64) {
    let mut a: u64 = 0;
    let mut b: u64 = 0;
    let ok = unsafe { sys::ipfs_ffi_bw_totals(&mut a, &mut b) };
    if ok == 1 {
        (a, b)
    } else {
        (0, 0)
    }
}

/// A running in-process c-ipfs node. Stops on `Drop`.
#[cfg(feature = "tui")]
pub mod tui;

pub struct Node {
    handle: u64,
}

// The C node registry is process-global and mutex-guarded (the gnostr-pool
// embedder drives nodes from multiple threads).
unsafe impl Send for Node {}
unsafe impl Sync for Node {}

impl Node {
    /// Start a node over an initialized repo. `online` joins the swarm.
    pub fn start(repo: &Path, online: bool) -> Result<Node> {
        let resolved = canonical_repo_path(repo, false)?;
        let p = cstr(&resolved.to_string_lossy())?;
        let h = unsafe { sys::ipfs_ffi_node_start(p.as_ptr(), online as u8) };
        if h == 0 {
            Err(last_error())
        } else {
            Ok(Node { handle: h })
        }
    }

    /// The raw FFI handle (for APIs not yet wrapped).
    pub fn handle(&self) -> u64 {
        self.handle
    }

    pub fn peer_id(&self) -> Result<String> {
        unsafe { take_string(sys::ipfs_ffi_node_peer_id(self.handle)) }
    }

    pub fn listening_addrs(&self) -> Result<String> {
        unsafe { take_string(sys::ipfs_ffi_node_listening_addrs(self.handle)) }
    }

    pub fn api_addrs(&self) -> Result<String> {
        unsafe { take_string(sys::ipfs_ffi_node_api_addrs(self.handle)) }
    }

    /// Connect to a peer multiaddr (`/ip4/.../tcp/.../p2p/<id>`).
    pub fn connect(&self, addr: &str) -> Result<()> {
        let a = cstr(addr)?;
        if unsafe { sys::ipfs_ffi_node_connect(self.handle, a.as_ptr()) } == 0 {
            Ok(())
        } else {
            Err(last_error())
        }
    }

    pub fn swarm_peers(&self) -> Result<String> {
        unsafe { take_string(sys::ipfs_ffi_swarm_peers(self.handle)) }
    }

    /// Add bytes to UnixFS; returns the CID string.
    pub fn add_bytes(&self, data: &[u8]) -> Result<String> {
        unsafe {
            take_string(sys::ipfs_ffi_unixfs_add_bytes(
                self.handle,
                data.as_ptr(),
                data.len(),
            ))
        }
    }

    /// Fetch a UnixFS file by CID.
    pub fn cat(&self, cid: &str) -> Result<Vec<u8>> {
        let c = cstr(cid)?;
        let mut out: *mut u8 = std::ptr::null_mut();
        let mut len: usize = 0;
        let rc = unsafe { sys::ipfs_ffi_unixfs_cat(self.handle, c.as_ptr(), &mut out, &mut len) };
        if rc == 0 {
            Ok(unsafe { take_buffer(out, len) })
        } else {
            Err(last_error())
        }
    }

    pub fn block_put(&self, data: &[u8]) -> Result<String> {
        unsafe {
            take_string(sys::ipfs_ffi_block_put(
                self.handle,
                data.as_ptr(),
                data.len(),
            ))
        }
    }

    pub fn block_get(&self, cid: &str) -> Result<Vec<u8>> {
        let c = cstr(cid)?;
        let mut out: *mut u8 = std::ptr::null_mut();
        let mut len: usize = 0;
        let rc = unsafe { sys::ipfs_ffi_block_get(self.handle, c.as_ptr(), &mut out, &mut len) };
        if rc == 0 {
            Ok(unsafe { take_buffer(out, len) })
        } else {
            Err(last_error())
        }
    }

    /// Publish on a gossipsub topic (wire-routed between in-process nodes).
    pub fn publish(&self, topic: &str, data: &[u8]) -> Result<()> {
        let t = cstr(topic)?;
        if unsafe {
            sys::ipfs_ffi_pubsub_publish(self.handle, t.as_ptr(), data.as_ptr(), data.len())
        } == 0
        {
            Ok(())
        } else {
            Err(last_error())
        }
    }

    /// Subscribe; the returned handle yields messages via `next`.
    pub fn subscribe(&self, topic: &str) -> Result<Subscription> {
        let t = cstr(topic)?;
        let h = unsafe { sys::ipfs_ffi_pubsub_subscribe(self.handle, t.as_ptr()) };
        if h == 0 {
            Err(last_error())
        } else {
            Ok(Subscription { handle: h })
        }
    }

    /// JSON list of peer ids meshed on `topic`.
    pub fn pubsub_peers(&self, topic: &str) -> Result<String> {
        let t = cstr(topic)?;
        unsafe { take_string(sys::ipfs_ffi_pubsub_peers(self.handle, t.as_ptr())) }
    }

    /// JSON list of topics with local subscriptions.
    pub fn pubsub_ls(&self) -> Result<String> {
        unsafe { take_string(sys::ipfs_ffi_pubsub_ls(self.handle)) }
    }

    /// Start the writable CoreAPI listener. Loopback-only unless
    /// `IPFS_FFI_ALLOW_NON_LOOPBACK_API` is set. `addr` like
    /// `/ip4/127.0.0.1/tcp/0` (0 = ephemeral); None = repo config default.
    /// Returns the bound multiaddr.
    pub fn start_api(&self, addr: Option<&str>) -> Result<String> {
        let a = cstr_opt(addr);
        unsafe {
            take_string(sys::ipfs_ffi_node_start_api(
                self.handle,
                a.as_ref().map_or(std::ptr::null(), |c| c.as_ptr()),
            ))
        }
    }

    /// Start the read-only gateway listener; returns the bound multiaddr.
    pub fn start_gateway(&self, addr: Option<&str>) -> Result<String> {
        let a = cstr_opt(addr);
        unsafe {
            take_string(sys::ipfs_ffi_node_start_gateway(
                self.handle,
                a.as_ref().map_or(std::ptr::null(), |c| c.as_ptr()),
            ))
        }
    }

    /// Serve a static directory under `prefix` on the gateway.
    pub fn add_static(&self, prefix: &str, dir: &Path) -> Result<()> {
        let p = cstr(prefix)?;
        let d = cstr(&dir.to_string_lossy())?;
        if unsafe { sys::ipfs_ffi_node_add_static(self.handle, p.as_ptr(), d.as_ptr()) } == 0 {
            Ok(())
        } else {
            Err(last_error())
        }
    }

    /// Generic command dispatch — argv WITHOUT the leading "ipfs" token
    /// (e.g. `["swarm", "peers"]`). Returns the command's emitted body.
    pub fn run_command(&self, repo: &Path, args: &[&str]) -> Result<String> {
        let resolved = canonical_repo_path(repo, false)?;
        let r = cstr(&resolved.to_string_lossy())?;
        let cargs: Vec<CString> = args.iter().map(|a| cstr(a)).collect::<Result<_>>()?;
        let ptrs: Vec<*const std::os::raw::c_char> = cargs.iter().map(|c| c.as_ptr()).collect();
        unsafe {
            take_string(sys::ipfs_ffi_run_command_on_node(
                r.as_ptr(),
                self.handle,
                ptrs.len() as std::os::raw::c_int,
                ptrs.as_ptr(),
            ))
        }
    }

    /// Stop the node explicitly (also happens on Drop).
    pub fn stop(self) -> Result<()> {
        let h = self.handle;
        std::mem::forget(self);
        if unsafe { sys::ipfs_ffi_node_stop(h) } == 0 {
            Ok(())
        } else {
            Err(last_error())
        }
    }
}

impl Drop for Node {
    fn drop(&mut self) {
        unsafe {
            sys::ipfs_ffi_node_stop(self.handle);
        }
    }
}

/// A pubsub message.
pub struct Message {
    pub data: Vec<u8>,
    /// Sender peer id (None when the sender is this process's own node).
    pub from: Option<String>,
}

/// An active pubsub subscription. Unsubscribes on `Drop`.
pub struct Subscription {
    handle: u64,
}

unsafe impl Send for Subscription {}

impl Subscription {
    /// Next message, waiting up to `timeout_ms`. `Ok(None)` = timeout.
    /// Errors after `unsubscribe()`/drop of the underlying subscription.
    pub fn next(&self, timeout_ms: i64) -> Result<Option<Message>> {
        let mut out: *mut u8 = std::ptr::null_mut();
        let mut len: usize = 0;
        let mut from: *mut std::os::raw::c_char = std::ptr::null_mut();
        let rc = unsafe {
            sys::ipfs_ffi_pubsub_next(self.handle, timeout_ms, &mut out, &mut len, &mut from)
        };
        match rc {
            1 => {
                let data = unsafe { take_buffer(out, len) };
                let sender = if from.is_null() {
                    None
                } else {
                    Some(unsafe { CStr::from_ptr(from).to_string_lossy().into_owned() })
                };
                if !from.is_null() {
                    unsafe { sys::ipfs_ffi_free_string(from) };
                }
                Ok(Some(Message { data, from: sender }))
            }
            0 => Ok(None),
            _ => Err(last_error()),
        }
    }
}

impl Drop for Subscription {
    fn drop(&mut self) {
        unsafe {
            sys::ipfs_ffi_pubsub_unsubscribe(self.handle);
        }
    }
}
