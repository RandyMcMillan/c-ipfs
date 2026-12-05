#pragma once

#include <stddef.h>

/**
 * gitignore-style ignore rules for recursive add (#35).
 *
 * Supported syntax (gitignore subset, aligned with git's conventions per
 * the owner decision of 2026-12-04):
 *   - one pattern per line; blank lines and '#' comments skipped
 *   - '!' negates (last matching rule wins); '\#' and '\!' escape a
 *     leading literal marker; backslash escapes any char in a pattern
 *   - trailing whitespace is stripped unless backslash-escaped
 *   - trailing '/' restricts the rule to directories
 *   - a pattern without '/' matches the basename at any depth
 *   - a pattern with '/' is anchored to the rules' base directory
 *   - '*' matches within a path segment, '?' one character, '**' any
 *     number of whole segments, '[...]' character classes with ranges
 *     and '!'/'^' negation
 */
struct IpfsIgnoreRules;

struct IpfsIgnoreRules* ipfs_ignore_rules_new(void);
void ipfs_ignore_rules_free(struct IpfsIgnoreRules* rules);

/** Parse one rule line. base_rel is the rules' base directory relative to
 * the walk root ("" for root-level rules). Returns 1 when the line
 * produced a rule (0 for blanks/comments — not an error). */
int ipfs_ignore_rules_add_line(struct IpfsIgnoreRules* rules, const char* line, const char* base_rel);

/** Load all rules from a file. Returns the number of rules added, or -1
 * when the file cannot be read. */
int ipfs_ignore_rules_load_file(struct IpfsIgnoreRules* rules, const char* path, const char* base_rel);

/** 1 when relpath (relative to the walk root, '/'-separated) is ignored
 * under last-match-wins; is_dir selects trailing-'/' rules. */
int ipfs_ignore_match(const struct IpfsIgnoreRules* rules, const char* relpath, int is_dir);

/** Tri-state variant for nested-rules precedence: -1 when no rule
 * matched, 0 when the deciding rule re-includes, 1 when it ignores.
 * Callers consult deeper rulesets first and fall through on -1. */
int ipfs_ignore_match_state(const struct IpfsIgnoreRules* rules, const char* relpath, int is_dir);

/** 1 when the ruleset holds no patterns. */
int ipfs_ignore_rules_empty(const struct IpfsIgnoreRules* rules);
