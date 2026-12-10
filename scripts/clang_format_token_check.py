#!/usr/bin/env python3
"""Read-only guard for style-only commits (docs/PLAN_CLANG_FORMAT.md).

Runs `clang-format --style=file` over every first-party .c/.h file and proves
the output is 100% token-identical: same C tokens, same preprocessor tokens,
and byte-for-byte identical string/char literals (JSON format strings, wire
protocol tags, escape sequences). Modifies nothing; exits 1 on any drift.
"""
import os
import re
import shutil
import subprocess
import sys

TOKEN_RE = re.compile(
    r'(?P<ws>[ \t\r\n\f\v]+)'
    r'|(?P<comment>//[^\n]*|/\*[\s\S]*?\*/)'
    r'|(?P<str>"(?:\\[\s\S]|[^"\\])*")'
    r"|(?P<chr>'(?:\\[\s\S]|[^'\\])*')"
    r'|(?P<ident>[A-Za-z_][A-Za-z0-9_]*)'
    r'|(?P<num>(?:\d|\.\d)(?:[A-Za-z0-9_.]|e[+-]|E[+-]|p[+-]|P[+-])*)'
    r'|(?P<op><<=|>>=|\.\.\.|->|\+\+|--|<<|>>|<=|>=|==|!=|&&|\|\||\*=|/=|%=|\+=|-=|&=|\^=|\|=|##|::)'
    r'|(?P<punct>[^\sA-Za-z0-9_])'
)

SPLICE_RE = re.compile(r"\\\r?\n")

EXCLUDED_PREFIXES = (
    "thirdparty/", "boringssl/", "libwebsockets/", "secp256k1/",
    "lmdb/", "c-libp2p/", "c-libnostr/", "helia/", "lsquic/",
)


def find_clang_format():
    env = os.environ.get("CLANG_FORMAT")
    if env:
        return env
    found = shutil.which("clang-format")
    if found:
        return found
    brew = "/opt/homebrew/opt/llvm/bin/clang-format"
    if os.path.isfile(brew) and os.access(brew, os.X_OK):
        return brew
    sys.exit("error: clang-format not found (set CLANG_FORMAT=/path/to/clang-format)")


def logical_tokens(src):
    spliced = SPLICE_RE.sub("", src)
    tokens = []
    literals = []
    pp_tokens = []
    in_pp = False
    at_line_start = True
    for m in TOKEN_RE.finditer(spliced):
        kind = m.lastgroup
        val = m.group()
        if kind in ("ws", "comment"):
            if "\n" in val:
                at_line_start = True
                in_pp = False
            continue
        if at_line_start and kind == "punct" and val == "#":
            in_pp = True
        at_line_start = False
        if in_pp:
            pp_tokens.append(val)
        tokens.append((kind, val))
        if kind in ("str", "chr"):
            literals.append((kind, val))
    return tokens, literals, pp_tokens


def main():
    clang_format = find_clang_format()
    files = subprocess.check_output(
        ["git", "ls-files", "*.c", "*.h"], text=True
    ).splitlines()
    files = [f for f in files if not f.startswith(EXCLUDED_PREFIXES)]
    print(f"Checking {len(files)} first-party C/H files with {clang_format}...")

    changed = 0
    failures = []
    total_literals = 0
    total_tokens = 0

    for path in files:
        with open(path, "r", encoding="utf-8", errors="surrogateescape") as f:
            orig = f.read()
        proc = subprocess.run(
            [clang_format, "--style=file", path],
            capture_output=True, text=True, errors="surrogateescape",
        )
        if proc.returncode != 0:
            failures.append((path, f"clang-format failed: {proc.stderr[:200]}"))
            continue
        fmt = proc.stdout
        if fmt != orig:
            changed += 1
        ot, ol, opp = logical_tokens(orig)
        ft, fl, fpp = logical_tokens(fmt)
        total_literals += len(ol)
        total_tokens += len(ot)
        if ol != fl:
            for i, (a, b) in enumerate(zip(ol, fl)):
                if a != b:
                    failures.append((path, f"literal #{i} changed: {a!r} -> {b!r}"))
                    break
            else:
                failures.append((path, f"literal count changed: {len(ol)} -> {len(fl)}"))
        elif opp != fpp:
            failures.append((path, "preprocessor directive tokens changed"))
        elif ot != ft:
            for i, (a, b) in enumerate(zip(ot, ft)):
                if a != b:
                    failures.append((path, f"C token #{i} changed: {a!r} -> {b!r}"))
                    break
            else:
                failures.append((path, f"C token count changed: {len(ot)} -> {len(ft)}"))

    print(f"Files clang-format would reformat: {changed}/{len(files)}")
    print(f"Compared {total_tokens:,} C tokens and {total_literals:,} string/char literals")
    if failures:
        print(f"FAILURES ({len(failures)}):")
        for path, msg in failures[:30]:
            print(f"  {path}: {msg}")
        sys.exit(1)
    print("PASS: 100% token-identical (all C tokens, string/char literals, and #define directives)")


if __name__ == "__main__":
    main()
