//! git-remote-ipfs: git remote helper for ipfs:// (fetch) and ipns://
//! (fetch+push) URLs. Thin shim over git_remote_ipfs_engine.rs.
//!
//! Usage by git: `git clone ipfs://<cid>` spawns
//! `git-remote-ipfs <remote> <url>` on PATH. Same daemon/IPFS_PATH
//! requirements as the C helper; blobs move in-process via the cipfs
//! crate, IPNS resolve/publish go through the `cipfs` CLI.
//!
//! One-time: git config --global protocol.ipfs.allow always

include!("../git_remote_engine.rs");

fn main() {
    main_entry();
}
