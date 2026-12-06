//! Locates libipfs.a and emits the link line proven against the shipped
//! release archives (see docs/EMBEDDING.md):
//!   CIPFS_LIB_DIR  — dir containing libipfs.a (or a release tarball's
//!                    unpack root with lib/libipfs.a)
//!   (unset)        — the c-ipfs repo root two levels up; errors with
//!                    instructions if libipfs.a has not been built.
use std::env;
use std::path::PathBuf;

fn main() {
    println!("cargo:rerun-if-env-changed=CIPFS_LIB_DIR");

    let search: Vec<PathBuf> = match env::var("CIPFS_LIB_DIR") {
        Ok(d) => {
            let p = PathBuf::from(&d);
            vec![p.clone(), p.join("lib")]
        }
        Err(_) => {
            let root = PathBuf::from(env::var("CARGO_MANIFEST_DIR").unwrap())
                .join("../..")
                .canonicalize()
                .expect("repo root");
            if !root.join("libipfs.a").exists() {
                panic!(
                    "libipfs.a not found at {} — run `make libipfs.a` at the \
                     c-ipfs repo root, or set CIPFS_LIB_DIR to a dir \
                     containing it (e.g. an unpacked libipfs_<ver>_<os>_<arch> \
                     release asset)",
                    root.display()
                );
            }
            vec![root]
        }
    };
    for d in &search {
        println!("cargo:rustc-link-search=native={}", d.display());
        // relink when the archive itself changes (a rebuilt libipfs.a must
        // not be masked by a stale cargo cache)
        let a = d.join("libipfs.a");
        if a.exists() {
            println!("cargo:rerun-if-changed={}", a.display());
        }
    }

    println!("cargo:rustc-link-lib=static=ipfs");
    for l in ["pthread", "resolv", "m", "curl", "z"] {
        println!("cargo:rustc-link-lib={l}");
    }
    // Release archives carry BoringSSL (C++) merged in: -lc++/-lstdc++ are
    // load-bearing there; -lssl/-lcrypto serve OpenSSL-flavor local builds
    // and are inert against release archives.
    if cfg!(target_os = "macos") {
        println!("cargo:rustc-link-search=native=/opt/homebrew/opt/openssl@3/lib");
        for l in ["ssl", "crypto", "c++"] {
            println!("cargo:rustc-link-lib={l}");
        }
        for f in ["SystemConfiguration", "CoreFoundation", "Security"] {
            println!("cargo:rustc-link-lib=framework={f}");
        }
    } else {
        for l in ["ssl", "crypto", "stdc++"] {
            println!("cargo:rustc-link-lib={l}");
        }
    }
}
