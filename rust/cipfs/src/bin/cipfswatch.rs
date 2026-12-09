//! `cipfswatch` — the Rust c-ipfswatch: watch a directory tree, add changed
//! files to a repo via the FFI (no HTTP hop — node.add_bytes directly).
//! Respects .ipfsignore with gitignore conventions (comments, ! negation,
//! trailing-/ dir-only, * ? globs, ** — a documented subset matching the C
//! watcher's ignore.c behavior for common cases).
//!
//! Usage:
//!   cipfswatch <repo-path> <watch-path> [--interval <ms>] [--once]

use std::collections::HashMap;
use std::path::{Path, PathBuf};
use std::process::ExitCode;
use std::time::SystemTime;

struct IgnoreRule {
    negated: bool,
    dir_only: bool,
    pattern: String,
}

fn load_ignore(root: &Path) -> Vec<IgnoreRule> {
    let mut rules = Vec::new();
    for name in [".ipfsignore"] {
        let Ok(text) = std::fs::read_to_string(root.join(name)) else {
            continue;
        };
        for line in text.lines() {
            let line = line.trim_end();
            if line.is_empty() || line.starts_with('#') {
                continue;
            }
            let (negated, pat) = match line.strip_prefix('!') {
                Some(rest) => (true, rest),
                None => (false, line),
            };
            let dir_only = pat.ends_with('/');
            rules.push(IgnoreRule {
                negated,
                dir_only,
                pattern: pat.trim_end_matches('/').to_string(),
            });
        }
    }
    rules
}

/// Minimal glob: * (within segment), ? (single char), ** (any depth).
fn glob_match(pattern: &str, path: &str) -> bool {
    fn seg_match(p: &str, s: &str) -> bool {
        // * and ? within one path segment
        let (p, s): (Vec<char>, Vec<char>) = (p.chars().collect(), s.chars().collect());
        let (mut pi, mut si) = (0usize, 0usize);
        let (mut star, mut mark) = (None::<usize>, 0usize);
        while si < s.len() {
            if pi < p.len() && (p[pi] == '?' || p[pi] == s[si]) {
                pi += 1;
                si += 1;
            } else if pi < p.len() && p[pi] == '*' {
                star = Some(pi);
                mark = si;
                pi += 1;
            } else if let Some(sp) = star {
                pi = sp + 1;
                mark += 1;
                si = mark;
            } else {
                return false;
            }
        }
        while pi < p.len() && p[pi] == '*' {
            pi += 1;
        }
        pi == p.len()
    }
    let pseg: Vec<&str> = pattern.split('/').collect();
    let sseg: Vec<&str> = path.split('/').collect();
    fn walk(p: &[&str], s: &[&str]) -> bool {
        if p.is_empty() {
            return s.is_empty();
        }
        if p[0] == "**" {
            for skip in 0..=s.len() {
                if walk(&p[1..], &s[skip..]) {
                    return true;
                }
            }
            return false;
        }
        if s.is_empty() {
            return false;
        }
        seg_match(p[0], s[0]) && walk(&p[1..], &s[1..])
    }
    walk(&pseg, &sseg)
}

fn is_ignored(rules: &[IgnoreRule], rel: &str, is_dir: bool) -> bool {
    let mut ignored = false;
    for r in rules {
        if r.dir_only && !is_dir {
            continue;
        }
        // match against the full relative path or any suffix segment
        if glob_match(&r.pattern, rel)
            || (!r.pattern.contains('/') && rel.split('/').any(|seg| glob_match(&r.pattern, seg)))
        {
            ignored = !r.negated;
        }
    }
    ignored
}

fn scan(root: &Path, rules: &[IgnoreRule]) -> HashMap<PathBuf, SystemTime> {
    let mut out = HashMap::new();
    let mut stack = vec![root.to_path_buf()];
    while let Some(dir) = stack.pop() {
        let Ok(entries) = std::fs::read_dir(&dir) else {
            continue;
        };
        for entry in entries.flatten() {
            let path = entry.path();
            let rel = path
                .strip_prefix(root)
                .unwrap_or(&path)
                .to_string_lossy()
                .into_owned();
            let is_dir = path.is_dir();
            if is_ignored(rules, &rel, is_dir) {
                continue;
            }
            if is_dir {
                stack.push(path);
            } else if let Ok(mtime) = entry.metadata().and_then(|m| m.modified()) {
                out.insert(path, mtime);
            }
        }
    }
    out
}

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.iter().any(|a| a == "--version") {
        println!("cipfswatch {}", cipfs::version());
        return ExitCode::SUCCESS;
    }
    let once = args.iter().any(|a| a == "--once");
    let interval: u64 = args
        .windows(2)
        .find(|w| w[0] == "--interval")
        .and_then(|w| w[1].parse().ok())
        .unwrap_or(1000);
    let positional: Vec<&String> = args
        .iter()
        .filter(|a| !a.starts_with("--") && args.iter().any(|b| b != *a))
        .filter(|a| *a != &args.get(1).cloned().unwrap_or_default())
        .collect();
    // simpler positional parse: first two non-flag args
    let mut pos = Vec::new();
    let mut i = 0;
    while i < args.len() {
        if args[i] == "--interval" {
            i += 2;
            continue;
        }
        if !args[i].starts_with("--") {
            pos.push(args[i].clone());
        }
        i += 1;
    }
    let _ = positional;
    if pos.len() < 2 {
        eprintln!(
            "cipfswatch {} — watch a tree, add changes via libipfs.a\n\
             \nUSAGE:\n  cipfswatch <repo-path> <watch-path> [--interval <ms>] [--once]",
            cipfs::version()
        );
        return ExitCode::from(2);
    }
    let (repo, watch) = (PathBuf::from(&pos[0]), PathBuf::from(&pos[1]));
    if !repo.is_dir() {
        if let Err(e) = cipfs::init_repo(&repo) {
            eprintln!("{e}");
            return ExitCode::FAILURE;
        }
    }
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
        "cipfswatch: watching {} via FFI (interval {}ms)",
        watch.display(),
        interval
    );
    loop {
        let rules = load_ignore(&watch);
        let current = scan(&watch, &rules);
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

use std::time::Duration;
