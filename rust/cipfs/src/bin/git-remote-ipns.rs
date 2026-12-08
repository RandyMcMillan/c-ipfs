//! git-remote-ipns: same helper as git-remote-ipfs, registered under the
//! ipns scheme so git's `ipns://` URLs resolve to this binary. The scheme
//! check in the engine keys off the URL, not argv[0], so behavior is
//! identical to git-remote-ipfs with an ipns:// URL.

include!("../git_remote_engine.rs");

fn main() {
    main_entry();
}
