//! Repo path resolution (relative `..`/`.`/symlinks) and init guards.

use std::path::PathBuf;

fn scratch(tag: &str) -> PathBuf {
    let p = std::env::temp_dir().join(format!(
        "cipfs-relpath-{tag}-{}-{}",
        std::process::id(),
        std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_nanos()
    ));
    let _ = std::fs::remove_dir_all(&p);
    p
}

#[test]
fn init_and_start_accept_relative_dotdot_and_symlink_paths() {
    let base = scratch("rel");
    std::fs::create_dir_all(base.join("child")).unwrap();

    cipfs::init_repo(&base.join("child/..")).unwrap();
    let canonical = std::fs::canonicalize(&base).unwrap();
    assert_eq!(
        cipfs::canonical_repo_path(&base.join("child/./.."), false).unwrap(),
        canonical
    );

    let node = cipfs::Node::start(&base.join("child/./.."), false).unwrap();
    assert!(!node.peer_id().unwrap().is_empty());
    node.stop().unwrap();

    #[cfg(unix)]
    {
        let link = base.with_extension("link");
        let _ = std::fs::remove_file(&link);
        std::os::unix::fs::symlink(&base, &link).unwrap();
        assert_eq!(cipfs::canonical_repo_path(&link, false).unwrap(), canonical);
        let node = cipfs::Node::start(&link, false).unwrap();
        assert!(!node.peer_id().unwrap().is_empty());
        node.stop().unwrap();
        let _ = std::fs::remove_file(&link);
    }

    let _ = std::fs::remove_dir_all(&base);
}

#[test]
fn init_accepts_empty_subdirs_and_never_half_initializes_over_data() {
    let base = scratch("guard-empty");
    std::fs::create_dir_all(base.join("datastore")).unwrap();
    std::fs::create_dir_all(base.join("blockstore")).unwrap();
    cipfs::init_repo(&base).unwrap();
    let _ = std::fs::remove_dir_all(&base);

    let base = scratch("guard-nonempty");
    std::fs::create_dir_all(base.join("datastore")).unwrap();
    std::fs::write(base.join("datastore/data.mdb"), b"existing").unwrap();
    assert!(cipfs::init_repo(&base).is_err());
    assert!(!base.join("config").exists(), "no partial config left behind");
    assert!(!base.join("repo.lock").exists(), "no partial repo.lock left behind");
    let _ = std::fs::remove_dir_all(&base);
}
