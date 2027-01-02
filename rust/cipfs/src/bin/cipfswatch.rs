//! `cipfswatch` — the Rust c-ipfswatch: watch a directory tree, add changed
//! files to a repo via the FFI (no HTTP hop — node.add_bytes directly).
//! Respects .ipfsignore at any depth with gitignore conventions (comments,
//! ! negation, \#/\' escapes, trailing-/ dir-only, anchored / and inner-/,
//! * ? globs, **, [..] classes) matching C cmd/ipfs/watch.c + ignore.c.
//!
//! Usage:
//!   cipfswatch <repo-path> <watch-path> [--interval <ms>] [--once] [--no-ignore]

use std::collections::HashMap;
use std::path::{Path, PathBuf};
use std::process::ExitCode;
use std::time::{Duration, SystemTime};

#[derive(Clone, Debug)]
struct IgnoreRule {
    negated: bool,
    dir_only: bool,
    anchored: bool,
    base_rel: String,
    pattern: String,
}

fn parse_ignore_line(raw: &str, base_rel: &str) -> Option<IgnoreRule> {
    let mut line = raw.trim_end_matches(['\n', '\r']);
    while let Some(rest) = line.strip_suffix([' ', '\t']) {
        let bs = rest.chars().rev().take_while(|&c| c == '\\').count();
        if bs % 2 == 1 {
            break;
        }
        line = rest;
    }
    if line.is_empty() {
        return None;
    }
    let (negated, mut pat) = match line.strip_prefix('!') {
        Some(rest) => (true, rest),
        None => (false, line),
    };
    if pat.starts_with('#') {
        return None;
    }
    let dir_only = pat.ends_with('/');
    if dir_only {
        pat = &pat[..pat.len() - 1];
    }
    if pat.is_empty() {
        return None;
    }
    let anchored = pat.starts_with('/') || pat.contains('/');
    let pattern = pat.strip_prefix('/').unwrap_or(pat).to_string();
    Some(IgnoreRule {
        negated,
        dir_only,
        anchored,
        base_rel: base_rel.to_string(),
        pattern,
    })
}

fn load_ignore_dir(dir_abs: &Path, base_rel: &str, rules: &mut Vec<IgnoreRule>) {
    let Ok(text) = std::fs::read_to_string(dir_abs.join(".ipfsignore")) else {
        return;
    };
    for line in text.lines() {
        if let Some(r) = parse_ignore_line(line, base_rel) {
            rules.push(r);
        }
    }
}

fn seg_match(pat: &[char], s: &[char]) -> bool {
    if pat.is_empty() {
        return s.is_empty();
    }
    match pat[0] {
        '*' => (0..=s.len()).any(|k| seg_match(&pat[1..], &s[k..])),
        '?' => !s.is_empty() && seg_match(&pat[1..], &s[1..]),
        '[' => {
            if s.is_empty() {
                return false;
            }
            let mut i = 1;
            let mut negate = false;
            if i < pat.len() && (pat[i] == '!' || pat[i] == '^') {
                negate = true;
                i += 1;
            }
            let mut matched = false;
            let mut first = true;
            let mut prev = None;
            while i < pat.len() && (!first && pat[i] != ']' || first) {
                first = false;
                let c = if pat[i] == '\\' && i + 1 < pat.len() {
                    i += 1;
                    pat[i]
                } else {
                    pat[i]
                };
                if c == '-' && i + 1 < pat.len() && pat[i + 1] != ']' {
                    if let Some(lo) = prev {
                        if lo <= s[0] && s[0] <= pat[i + 1] {
                            matched = true;
                        }
                    }
                    i += 2;
                    prev = None;
                    continue;
                }
                if c == s[0] {
                    matched = true;
                }
                prev = Some(c);
                i += 1;
            }
            if i >= pat.len() || pat[i] != ']' {
                return s[0] == '[' && seg_match(&pat[1..], &s[1..]);
            }
            (matched != negate) && seg_match(&pat[i + 1..], &s[1..])
        }
        '\\' if pat.len() > 1 => !s.is_empty() && pat[1] == s[0] && seg_match(&pat[2..], &s[1..]),
        c => !s.is_empty() && c == s[0] && seg_match(&pat[1..], &s[1..]),
    }
}

fn glob_match(pattern: &str, path: &str) -> bool {
    if let Some(rest) = pattern.strip_prefix("**/") {
        if glob_match(rest, path) {
            return true;
        }
        return path
            .match_indices('/')
            .any(|(i, _)| glob_match(pattern, &path[i + 1..]));
    }
    if pattern == "**" {
        return true;
    }
    let pseg: Vec<&str> = pattern.split('/').collect();
    let sseg: Vec<&str> = path.split('/').collect();
    fn walk(p: &[&str], s: &[&str]) -> bool {
        if p.is_empty() {
            return s.is_empty();
        }
        if p[0] == "**" {
            if p.len() == 1 {
                return true;
            }
            return (0..=s.len()).any(|k| walk(&p[1..], &s[k..]));
        }
        if s.is_empty() {
            return p == ["**"];
        }
        let pc: Vec<char> = p[0].chars().collect();
        let sc: Vec<char> = s[0].chars().collect();
        seg_match(&pc, &sc) && walk(&p[1..], &s[1..])
    }
    walk(&pseg, &sseg)
}

fn is_ignored(rules: &[IgnoreRule], rel: &str, is_dir: bool) -> bool {
    let mut ignored = false;
    for r in rules {
        if r.dir_only && !is_dir {
            continue;
        }
        let view = if r.base_rel.is_empty() {
            rel
        } else if let Some(v) = rel.strip_prefix(&r.base_rel).and_then(|v| v.strip_prefix('/')) {
            v
        } else {
            continue;
        };
        let hit = if r.anchored {
            glob_match(&r.pattern, view)
        } else {
            let base = view.rsplit('/').next().unwrap_or(view);
            let pc: Vec<char> = r.pattern.chars().collect();
            let bc: Vec<char> = base.chars().collect();
            seg_match(&pc, &bc)
        };
        if hit {
            ignored = !r.negated;
        }
    }
    ignored
}

fn scan_dir(
    root: &Path,
    dir: &Path,
    base_rel: &str,
    no_ignore: bool,
    rules: &mut Vec<IgnoreRule>,
    out: &mut HashMap<PathBuf, SystemTime>,
) {
    let mark = rules.len();
    if !no_ignore {
        load_ignore_dir(dir, base_rel, rules);
    }
    let Ok(entries) = std::fs::read_dir(dir) else {
        rules.truncate(mark);
        return;
    };
    for entry in entries.flatten() {
        let path = entry.path();
        let name = entry.file_name();
        if name == ".ipfsignore" {
            continue;
        }
        let rel = path
            .strip_prefix(root)
            .unwrap_or(&path)
            .to_string_lossy()
            .replace('\\', "/");
        let is_dir = path.is_dir();
        if !no_ignore && is_ignored(rules, &rel, is_dir) {
            continue;
        }
        if is_dir {
            scan_dir(root, &path, &rel, no_ignore, rules, out);
        } else if let Ok(mtime) = entry.metadata().and_then(|m| m.modified()) {
            out.insert(path, mtime);
        }
    }
    rules.truncate(mark);
}

fn scan(root: &Path, no_ignore: bool) -> HashMap<PathBuf, SystemTime> {
    let mut out = HashMap::new();
    let mut rules = Vec::new();
    let root = std::fs::canonicalize(root).unwrap_or_else(|_| root.to_path_buf());
    scan_dir(&root, &root, "", no_ignore, &mut rules, &mut out);
    out
}

fn usage() {
    eprintln!(
        "cipfswatch {} — watch a tree, add changes via libipfs.a\n\
         \nUSAGE:\n  \
         cipfswatch <repo-path> <watch-path> [--interval <ms>] [--once] [--no-ignore]\n\n\
         .ipfsignore files are honored at any depth (gitignore conventions;\n\
         symlink .ipfsignore -> .gitignore to reuse git rules). The .ipfsignore\n\
         file itself is never added. --no-ignore disables rule filtering.",
        cipfs::version()
    );
}

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.iter().any(|a| a == "--version") {
        println!("cipfswatch {}", cipfs::version());
        return ExitCode::SUCCESS;
    }
    if args.iter().any(|a| a == "--help" || a == "-h") {
        usage();
        return ExitCode::SUCCESS;
    }
    let once = args.iter().any(|a| a == "--once");
    let no_ignore = args.iter().any(|a| a == "--no-ignore");
    let mut interval: u64 = 1000;
    let mut pos = Vec::new();
    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--interval" => {
                interval = args
                    .get(i + 1)
                    .and_then(|s| s.parse().ok())
                    .unwrap_or(1000);
                i += 2;
            }
            "--once" | "--no-ignore" => i += 1,
            flag if flag.starts_with('-') => {
                eprintln!("cipfswatch: unknown flag {flag}");
                usage();
                return ExitCode::from(2);
            }
            _ => {
                pos.push(args[i].clone());
                i += 1;
            }
        }
    }
    if pos.len() != 2 {
        usage();
        return ExitCode::from(2);
    }
    let repo = PathBuf::from(&pos[0]);
    if !repo.is_dir() {
        if let Err(e) = cipfs::init_repo(&repo) {
            eprintln!("{e}");
            return ExitCode::FAILURE;
        }
    }
    let watch = match std::fs::canonicalize(&pos[1]) {
        Ok(w) => w,
        Err(e) => {
            eprintln!("cipfswatch: {}: {e}", pos[1]);
            return ExitCode::FAILURE;
        }
    };
    let node = match cipfs::Node::start(&repo, false) {
        Ok(n) => n,
        Err(e) => {
            eprintln!("{e}");
            return ExitCode::FAILURE;
        }
    };

    let mut known: HashMap<PathBuf, SystemTime> = HashMap::new();
    let mut known_cids: HashMap<PathBuf, String> = HashMap::new();
    eprintln!(
        "cipfswatch: watching {} via FFI (interval {}ms, ignore {})",
        watch.display(),
        interval,
        if no_ignore { "off" } else { "on" }
    );
    loop {
        let current = scan(&watch, no_ignore);
        for (path, mtime) in &current {
            let changed = known.get(path) != Some(mtime);
            if !changed {
                continue;
            }
            match std::fs::read(path).ok().map(|d| node.add_bytes(&d)) {
                Some(Ok(cid)) => {
                    if known_cids.get(path) != Some(&cid) {
                        let rel = path.strip_prefix(&watch).unwrap_or(path);
                        println!("added {cid} {}", rel.display());
                        known_cids.insert(path.clone(), cid);
                    }
                }
                Some(Err(e)) => eprintln!("add failed for {}: {e}", path.display()),
                None => {}
            }
        }
        known = current;
        if once {
            break;
        }
        std::thread::sleep(Duration::from_millis(interval));
    }
    let _ = node.stop();
    ExitCode::SUCCESS
}

#[cfg(test)]
mod tests {
    use super::*;

    fn tmp(tag: &str) -> PathBuf {
        let p = std::env::temp_dir().join(format!("cipfswatch-test-{tag}-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&p);
        std::fs::create_dir_all(&p).unwrap();
        p
    }

    #[test]
    fn relative_canonical_nested_and_no_ignore_match_c_conventions() {
        let root = tmp("scan");
        std::fs::create_dir_all(root.join("child/sub")).unwrap();
        std::fs::write(root.join(".ipfsignore"), "*.log\n/root-only.txt\n").unwrap();
        std::fs::write(root.join("child/.ipfsignore"), "!keep.log\n\\#tag\n").unwrap();
        std::fs::write(root.join("keep.log"), "x").unwrap();
        std::fs::write(root.join("root-only.txt"), "x").unwrap();
        std::fs::write(root.join("child/root-only.txt"), "x").unwrap();
        std::fs::write(root.join("child/sub/keep.log"), "x").unwrap();
        std::fs::write(root.join("child/sub/other.log"), "x").unwrap();
        std::fs::write(root.join("child/sub/#tag"), "x").unwrap();
        std::fs::write(root.join("child/sub/plain.txt"), "x").unwrap();

        let canon = std::fs::canonicalize(&root).unwrap();
        let a = scan(&canon, false);
        let b = scan(&root.join("child/.."), false);
        let mut names_a: Vec<_> = a.keys().map(|p| p.strip_prefix(&canon).unwrap().to_path_buf()).collect();
        let mut names_b: Vec<_> = b.keys().map(|p| p.strip_prefix(&canon).unwrap().to_path_buf()).collect();
        names_a.sort();
        names_b.sort();
        assert_eq!(names_a, names_b);
        assert_eq!(
            names_a,
            vec![
                PathBuf::from("child/root-only.txt"),
                PathBuf::from("child/sub/keep.log"),
                PathBuf::from("child/sub/plain.txt"),
            ],
            ".ipfsignore, *.log (except nested !keep.log), /root-only.txt, and \\#tag filtered"
        );

        let all = scan(&canon, true);
        assert_eq!(all.len(), 7, "--no-ignore adds everything except .ipfsignore itself");
        assert!(!all.keys().any(|p| p.ends_with(".ipfsignore")));

        let _ = std::fs::remove_dir_all(&root);
    }

    #[test]
    fn symlinked_gitignore_is_honored() {
        let root = tmp("symlink");
        std::fs::write(root.join(".gitignore"), "*.tmp\n").unwrap();
        #[cfg(unix)]
        std::os::unix::fs::symlink(".gitignore", root.join(".ipfsignore")).unwrap();
        #[cfg(windows)]
        std::os::windows::fs::symlink_file(".gitignore", root.join(".ipfsignore")).unwrap();
        std::fs::write(root.join("a.tmp"), "x").unwrap();
        std::fs::write(root.join("a.txt"), "x").unwrap();
        let got = scan(&std::fs::canonicalize(&root).unwrap(), false);
        assert!(got.keys().any(|p| p.ends_with("a.txt")));
        assert!(!got.keys().any(|p| p.ends_with("a.tmp")), "*.tmp ignored via symlink");
        assert!(!got.keys().any(|p| p.ends_with(".ipfsignore")));
        let _ = std::fs::remove_dir_all(&root);
    }
}
