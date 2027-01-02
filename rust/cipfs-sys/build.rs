//! Locates libipfs.a and emits the link line proven against the shipped
//! release archives (see docs/EMBEDDING.md):
//!   CIPFS_LIB_DIR  — dir containing libipfs.a (or a release tarball's
//!                    unpack root with lib/libipfs.a)
//!   (unset)        — the c-ipfs repo root two levels up; errors with
//!                    instructions if libipfs.a has not been built.
use std::env;
use std::path::PathBuf;
use std::process::Command;

/// The release whose libipfs.a this crate version links by default.
/// Bumped alongside crate releases.
const LIBIPFS_RELEASE: &str = "0.7.0";

fn download_pinned_archive() -> PathBuf {
    // Branch on the cargo --target, not the build script's host (env::consts):
    // a macOS host checking for windows-msvc must not fetch the darwin asset.
    let os = env::var("CARGO_CFG_TARGET_OS").unwrap_or_else(|_| env::consts::OS.to_string());
    let arch = env::var("CARGO_CFG_TARGET_ARCH").unwrap_or_else(|_| env::consts::ARCH.to_string());
    let asset = match (os.as_str(), arch.as_str()) {
        ("macos", "aarch64") => "darwin_arm64",
        ("macos", "x86_64") => "darwin_amd64",
        ("linux", "x86_64") => "linux_amd64",
        // published by the ubuntu-24.04-arm leg since 0.4.9; on older
        // pinned releases the download below 404s with a clear error
        ("linux", "aarch64") => "linux_arm64",
        ("windows", "x86_64") => panic!(
            "no prebuilt windows libipfs yet — the windows embed package lands \
             with PLAN_WINDOWS.md Stage 4 (after Phase 1 green); until then set \
             CIPFS_LIB_DIR to a dir with a locally built libipfs.a (make libipfs.a)"
        ),
        (os, arch) => panic!(
            "no prebuilt libipfs.a for {os}/{arch} — set CIPFS_LIB_DIR to a \
             dir containing a locally built libipfs.a (make libipfs.a)"
        ),
    };
    let name = format!("libipfs_{LIBIPFS_RELEASE}_{asset}");
    let dl = PathBuf::from(env::var("OUT_DIR").unwrap()).join("libipfs-dl");
    // the tarball contains its own top-level dir of the same name
    let unpacked = dl.join(&name);
    let archive = unpacked.join("lib/libipfs.a");
    if archive.exists() {
        return unpacked; // cached from a previous build
    }
    let base =
        format!("https://github.com/RandyMcMillan/c-ipfs/releases/download/v{LIBIPFS_RELEASE}");
    std::fs::create_dir_all(&dl).unwrap();
    for f in [format!("{name}.tar.gz"), format!("{name}.tar.gz.sha256")] {
        let st = Command::new("curl")
            .args(["-sSfL", "-o"])
            .arg(dl.join(&f))
            .arg(format!("{base}/{f}"))
            .status()
            .expect("curl (required for the libipfs.a download fallback)");
        assert!(st.success(), "download failed: {f}");
    }
    // Verify the checksum. Minimal containers (alpine without perl) have
    // no `shasum` — try coreutils/busybox `sha256sum` first, perl's
    // `shasum` as the fallback (pool upstream note).
    let check = Command::new("sha256sum")
        .args(["-c"])
        .arg(format!("{name}.tar.gz.sha256"))
        .current_dir(&dl)
        .status()
        .or_else(|_| {
            Command::new("shasum")
                .args(["-a", "256", "-c"])
                .arg(format!("{name}.tar.gz.sha256"))
                .current_dir(&dl)
                .status()
        })
        .expect("sha256sum or shasum (one is required to verify the libipfs.a download)");
    assert!(check.success(), "sha256 verification failed for {name}.tar.gz");
    let st = Command::new("tar")
        .arg("-xzf")
        .arg(dl.join(format!("{name}.tar.gz")))
        .current_dir(&dl)
        .status()
        .expect("tar");
    assert!(st.success(), "unpack failed");
    assert!(archive.exists(), "archive missing after unpack");
    unpacked
}

fn main() {
    println!("cargo:rerun-if-env-changed=CIPFS_LIB_DIR");

    let search: Vec<PathBuf> = match env::var("CIPFS_LIB_DIR") {
        Ok(d) => {
            let p = PathBuf::from(&d);
            vec![p.clone(), p.join("lib")]
        }
        Err(_) => {
            // In-repo build: use the repo root's libipfs.a when present.
            let root = PathBuf::from(env::var("CARGO_MANIFEST_DIR").unwrap())
                .join("../..")
                .canonicalize()
                .expect("repo root");
            if root.join("libipfs.a").exists() {
                vec![root]
            } else {
                // crates.io consumer path: download the pinned release
                // archive for this platform and verify it against the
                // release's sha256 sidecar (same trust shape as the
                // Homebrew formula).
                let unpacked = download_pinned_archive();
                vec![unpacked.clone(), unpacked.join("lib")]
            }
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
    // -lc++/-lstdc++ are load-bearing for BoringSSL-flavor archives (C++
    // objects merged in). -lssl/-lcrypto serve OpenSSL-flavor local builds
    // ONLY: against a BoringSSL-flavor archive they resolve no symbols, but
    // with a system OpenSSL installed the linker still records a dynamic
    // dependency on it — the v0.3.4 macOS rust bins shipped linked against
    // Homebrew's libssl.3.dylib and dyld rejected it under hardened runtime
    // (Team-ID mismatch; caught by the Homebrew formula test). Emit the ssl
    // libs only when the archive actually needs them.
    // Host-vs-target note: branch on CARGO_CFG_TARGET_OS (the cargo --target),
    // NOT cfg!(target_os) — that evaluates for the build script's HOST, which
    // emitted `framework=` directives for a windows-msvc cargo check from
    // macOS ("library kind `framework` is only supported on Apple targets").
    let target_os = std::env::var("CARGO_CFG_TARGET_OS").unwrap_or_default();
    let boringssl = is_boringssl_flavor(&search[0]);
    if target_os == "macos" {
        // Homebrew's prefix is arch-dependent: /opt/homebrew (Apple Silicon)
        // vs /usr/local (Intel) — hardcoding the arm64 path broke the
        // macos-15-intel release leg ("ld: library 'ssl' not found",
        // v0.3.4 run 47723068173). Ask brew, then probe both prefixes.
        println!("cargo:rerun-if-env-changed=OPENSSL_PREFIX");
        let prefix = std::env::var("OPENSSL_PREFIX")
            .ok()
            .filter(|p| !p.is_empty())
            .or_else(|| {
                std::process::Command::new("brew")
                    .args(["--prefix", "openssl@3"])
                    .output()
                    .ok()
                    .filter(|o| o.status.success())
                    .map(|o| String::from_utf8_lossy(&o.stdout).trim().to_string())
                    .filter(|p| !p.is_empty())
            })
            .unwrap_or_else(|| {
                ["/opt/homebrew/opt/openssl@3", "/usr/local/opt/openssl@3"]
                    .iter()
                    .find(|c| std::path::Path::new(c).exists())
                    .unwrap_or(&"/opt/homebrew/opt/openssl@3")
                    .to_string()
            });
        println!("cargo:rustc-link-search=native={prefix}/lib");
        if !boringssl {
            for l in ["ssl", "crypto"] {
                println!("cargo:rustc-link-lib={l}");
            }
        }
        println!("cargo:rustc-link-lib=c++");
        for f in ["SystemConfiguration", "CoreFoundation", "Security"] {
            println!("cargo:rustc-link-lib=framework={f}");
        }
    } else if target_os == "windows" {
        // No C++ runtime / glibc shim directives: the archive's C++ symbols
        // resolve through the windows embed package (PLAN_WINDOWS.md Stage 4);
        // msvc linking additionally waits for the shared-DLL import lib.
        if !boringssl {
            for l in ["ssl", "crypto"] {
                println!("cargo:rustc-link-lib={l}");
            }
        }
    } else {
        if !boringssl {
            for l in ["ssl", "crypto"] {
                println!("cargo:rustc-link-lib={l}");
            }
        }
        println!("cargo:rustc-link-lib=stdc++");
        if target_os == "linux" {
            emit_glibc_isoc23_shim();
        }
    }
}

/// Release archives are built on modern ubuntu (glibc >= 2.38, gcc >= 13);
/// translation units that define _GNU_SOURCE then reference the C23 variants
/// __isoc23_strtol/fscanf/... which older glibc lacks — consumers on
/// bookworm and friends fail to link the archive. Emit a weak-forward static
/// shim: a glibc that provides the real symbols overrides the weak ones; an
/// older glibc gets the forwards (identical semantics for the version/int
/// parsing the archive performs).
fn emit_glibc_isoc23_shim() {
    if env::var("CARGO_CFG_TARGET_ENV").as_deref() != Ok("gnu") {
        return; // musl has no isoc23 family
    }
    let out = PathBuf::from(env::var("OUT_DIR").unwrap());
    let src = out.join("glibc_isoc23_compat.c");
    std::fs::write(&src, r#"
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>

long __isoc23_strtol(const char *nptr, char **endptr, int base) __attribute__((weak));
long __isoc23_strtol(const char *nptr, char **endptr, int base) { return strtol(nptr, endptr, base); }
long long __isoc23_strtoll(const char *nptr, char **endptr, int base) __attribute__((weak));
long long __isoc23_strtoll(const char *nptr, char **endptr, int base) { return strtoll(nptr, endptr, base); }
unsigned long __isoc23_strtoul(const char *nptr, char **endptr, int base) __attribute__((weak));
unsigned long __isoc23_strtoul(const char *nptr, char **endptr, int base) { return strtoul(nptr, endptr, base); }
unsigned long long __isoc23_strtoull(const char *nptr, char **endptr, int base) __attribute__((weak));
unsigned long long __isoc23_strtoull(const char *nptr, char **endptr, int base) { return strtoull(nptr, endptr, base); }
int __isoc23_fscanf(FILE *stream, const char *format, ...) __attribute__((weak));
int __isoc23_fscanf(FILE *stream, const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    int r = vfscanf(stream, format, ap);
    va_end(ap);
    return r;
}
"#)
    .expect("write glibc isoc23 shim");
    let obj = out.join("glibc_isoc23_compat.o");
    let st = Command::new("cc")
        .arg("-c")
        .arg(&src)
        .arg("-o")
        .arg(&obj)
        .status()
        .expect("cc (required for the glibc isoc23 shim)");
    assert!(st.success(), "glibc isoc23 shim compile failed");
    let lib = out.join("libglibcshim.a");
    let _ = std::fs::remove_file(&lib);
    let st = Command::new("ar")
        .arg("rcs")
        .arg(&lib)
        .arg(&obj)
        .status()
        .expect("ar (required for the glibc isoc23 shim)");
    assert!(st.success(), "glibc isoc23 shim archive failed");
    println!("cargo:rustc-link-search=native={}", out.display());
    println!("cargo:rustc-link-lib=static=glibcshim");
}

/// True when the libipfs.a we are linking carries BoringSSL merged in
/// (every release asset; local HAS_LSQUIC=true builds).
fn is_boringssl_flavor(lib_dir: &std::path::Path) -> bool {
    // The Makefile stamps the flavor next to libipfs.a.
    if let Ok(s) = std::fs::read_to_string(lib_dir.join(".build-flavor")) {
        return s.trim() == "lsquic";
    }
    // No stamp (unpacked release tarball, foreign build): ask the archive
    // for a BoringSSL-only symbol. EVP_AEAD_CTX_new exists in BoringSSL and
    // in no OpenSSL release. grep -q exits on the first match so nm does
    // not have to scan the whole (large) archive. Release tarballs keep the
    // archive under lib/ — probe BOTH layouts: checking only the top level
    // made every crates.io consumer look like an OpenSSL-flavor build and
    // re-emitted -lssl/-lcrypto (broken links on lld-default toolchains;
    // cipfs publish-verify failure on v0.3.4).
    for archive in [lib_dir.join("libipfs.a"), lib_dir.join("lib/libipfs.a")] {
        if !archive.exists() {
            continue;
        }
        if let Ok(st) = Command::new("sh")
            .arg("-c")
            .arg(format!(
                "nm '{}' 2>/dev/null | grep -qm1 EVP_AEAD_CTX_new",
                archive.display()
            ))
            .status()
        {
            return st.success();
        }
    }
    false
}
