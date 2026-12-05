#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <ctype.h>

#include "ipfs/importer/ignore.h"

struct ignore_rule {
	char* pattern;      /* normalized: no leading '!', no trailing '/' */
	char* base;         /* rules' base dir relative to walk root ("" = root) */
	int negated;
	int dir_only;
	int anchored;       /* contains '/' (after normalization) */
	struct ignore_rule* next;
};

struct IpfsIgnoreRules {
	struct ignore_rule* head;
	struct ignore_rule* tail;
	int count;
};

struct IpfsIgnoreRules* ipfs_ignore_rules_new(void) {
	return (struct IpfsIgnoreRules*)calloc(1, sizeof(struct IpfsIgnoreRules));
}

void ipfs_ignore_rules_free(struct IpfsIgnoreRules* rules) {
	if (rules == NULL)
		return;
	struct ignore_rule* r = rules->head;
	while (r != NULL) {
		struct ignore_rule* n = r->next;
		free(r->pattern);
		free(r->base);
		free(r);
		r = n;
	}
	free(rules);
}

int ipfs_ignore_rules_empty(const struct IpfsIgnoreRules* rules) {
	return rules == NULL || rules->count == 0;
}

int ipfs_ignore_rules_add_line(struct IpfsIgnoreRules* rules, const char* line, const char* base_rel) {
	if (rules == NULL || line == NULL)
		return 0;
	char buf[1024];
	snprintf(buf, sizeof(buf), "%s", line);
	/* trim EOL always; other trailing whitespace only when not
	 * backslash-escaped (git's trailing-space rule — the matcher
	 * unescapes "\ " to a literal space) */
	size_t len = strlen(buf);
	while (len > 0 && (buf[len-1] == '\n' || buf[len-1] == '\r'))
		buf[--len] = '\0';
	while (len > 0 && (buf[len-1] == ' ' || buf[len-1] == '\t')) {
		size_t bs = 0, i = len - 1;
		while (i > 0 && buf[i-1] == '\\') {
			bs++;
			i--;
		}
		if (bs % 2 == 1)
			break;
		buf[--len] = '\0';
	}
	if (len == 0)
		return 0;

	struct ignore_rule* r = (struct ignore_rule*)calloc(1, sizeof(*r));
	if (r == NULL)
		return 0;
	char* p = buf;
	if (*p == '!') {
		r->negated = 1;
		p++;
	}
	if (p[0] == '\\' && (p[1] == '#' || p[1] == '!')) {
		p++; /* escaped leading marker: a literal, not comment/negation */
	} else if (*p == '#') {
		free(r);
		return 0;
	}
	len = strlen(p);
	if (len == 0) {
		free(r);
		return 0;
	}
	/* git dir-only rule: a trailing '/' restricts the match to
	 * directories (gitignore alignment, owner decision 2026-12-04 —
	 * replaces the old deliberate match-nothing behavior) */
	if (p[len-1] == '/') {
		r->dir_only = 1;
		p[--len] = '\0';
		if (len == 0) {
			free(r);
			return 0;
		}
	}
	if (p[0] == '/') {
		r->anchored = 1;
		p++;
		len--;
	} else if (memchr(p, '/', len) != NULL) {
		r->anchored = 1;
	}
	r->pattern = (char*)malloc(len + 1);
	if (r->pattern == NULL) {
		free(r);
		return 0;
	}
	memcpy(r->pattern, p, len);
	r->pattern[len] = '\0';
	r->base = strdup(base_rel != NULL ? base_rel : "");
	if (r->base == NULL) {
		free(r->pattern);
		free(r);
		return 0;
	}
	if (rules->tail != NULL)
		rules->tail->next = r;
	else
		rules->head = r;
	rules->tail = r;
	rules->count++;
	return 1;
}

int ipfs_ignore_rules_load_file(struct IpfsIgnoreRules* rules, const char* path, const char* base_rel) {
	FILE* f = fopen(path, "rb");
	if (f == NULL)
		return -1;
	char line[1024];
	int added = 0;
	while (fgets(line, sizeof(line), f) != NULL)
		added += ipfs_ignore_rules_add_line(rules, line, base_rel);
	fclose(f);
	return added;
}

/* [...] character class per wildmatch: optional '!'/'^' negation, 'a-z'
 * ranges, ']' literal when first, backslash escapes. On success sets
 * *end_out past the closing ']' and returns 0/1 for no-match/match;
 * returns -1 when the class is unterminated ('[' is then a literal). */
static int class_match_one(const char* pat, char c, const char** end_out) {
	const char* p = pat + 1;
	int negate = 0, matched = 0, first = 1, have_prev = 0;
	char prev = 0;
	if (*p == '!' || *p == '^') {
		negate = 1;
		p++;
	}
	while (*p != '\0' && (first || *p != ']')) {
		first = 0;
		if (*p == '\\' && p[1] != '\0')
			p++;
		if (*p == '-' && have_prev && p[1] != '\0' && p[1] != ']') {
			char hi = p[1];
			if ((unsigned char)c >= (unsigned char)prev && (unsigned char)c <= (unsigned char)hi)
				matched = 1;
			p += 2;
			have_prev = 0;
			prev = 0;
			continue;
		}
		if (*p == c)
			matched = 1;
		prev = *p;
		have_prev = 1;
		p++;
	}
	if (*p != ']')
		return -1;
	*end_out = p + 1;
	return matched != negate;
}

/* glob match within one path segment: * ? [...] and literal chars */
static int seg_match(const char* pat, const char* str) {
	if (*pat == '\0')
		return *str == '\0';
	if (*pat == '*') {
		for (const char* s = str; ; s++) {
			if (seg_match(pat + 1, s))
				return 1;
			if (*s == '\0')
				return 0;
		}
	}
	if (*pat == '?')
		return *str != '\0' && seg_match(pat + 1, str + 1);
	if (*pat == '[') {
		if (*str == '\0')
			return 0;
		const char* after = NULL;
		int m = class_match_one(pat, *str, &after);
		if (m < 0)
			return *str == '[' && seg_match(pat + 1, str + 1);
		if (!m)
			return 0;
		return seg_match(after, str + 1);
	}
	if (*pat == '\\' && pat[1] != '\0')
		pat++; /* escaped literal */
	return *pat == *str && seg_match(pat + 1, str + 1);
}

/* full-path glob: like seg_match but '**' as a whole segment spans any
 * number of segments; '/' must match '/' */
static int glob_match(const char* pat, const char* str) {
	if (strncmp(pat, "**/", 3) == 0) {
		/* double-star slash matches zero or more whole segments */
		const char* rest = pat + 3;
		const char* s = str;
		for (;;) {
			if (glob_match(rest, s))
				return 1;
			const char* slash = strchr(s, '/');
			if (slash == NULL)
				return 0;
			s = slash + 1;
		}
	}
	if (strcmp(pat, "**") == 0)
		return 1;
	const char* pslash = strchr(pat, '/');
	const char* sslash = strchr(str, '/');
	if (pslash == NULL || sslash == NULL) {
		if (pslash != NULL || sslash != NULL) {
			/* one side has more segments: only '**' can absorb them */
			if (pslash != NULL && (size_t)(pslash - pat) == 2 && strncmp(pat, "**", 2) == 0)
				return 1;
			if (pslash == NULL && sslash != NULL)
				return 0;
			if (pslash != NULL && sslash == NULL) {
				/* "dir/**" matches "dir" itself: ** spans zero segments */
				if (strcmp(pslash + 1, "**") == 0) {
					char seg[256];
					size_t plen = (size_t)(pslash - pat);
					if (plen >= sizeof(seg))
						return 0;
					memcpy(seg, pat, plen);
					seg[plen] = '\0';
					return seg_match(seg, str);
				}
				return 0;
			}
		}
		return seg_match(pat, str);
	}
	size_t plen = (size_t)(pslash - pat);
	size_t slen = (size_t)(sslash - str);
	char pseg[256], sseg[256];
	if (plen >= sizeof(pseg) || slen >= sizeof(sseg))
		return 0;
	memcpy(pseg, pat, plen);
	pseg[plen] = '\0';
	memcpy(sseg, str, slen);
	sseg[slen] = '\0';
	if (strcmp(pseg, "**") == 0) {
		/* '**' absorbs zero or more segments before the remainder */
		const char* rest = pslash + 1;
		const char* s = str;
		for (;;) {
			if (glob_match(rest, s))
				return 1;
			const char* ns = strchr(s, '/');
			if (ns == NULL)
				return 0;
			s = ns + 1;
		}
	}
	if (!seg_match(pseg, sseg))
		return 0;
	return glob_match(pslash + 1, sslash + 1);
}

/* the portion of relpath a rule applies to: rules from a subdirectory's
 * file only see paths under their base */
static const char* rule_view(const struct ignore_rule* r, const char* relpath) {
	size_t blen = strlen(r->base);
	if (blen == 0)
		return relpath;
	if (strncmp(relpath, r->base, blen) != 0)
		return NULL;
	if (relpath[blen] != '/')
		return NULL;
	return relpath + blen + 1;
}

/* tri-state match for nested-rules precedence: -1 when no rule matched,
 * 0 when the deciding rule re-includes, 1 when it ignores */
int ipfs_ignore_match_state(const struct IpfsIgnoreRules* rules, const char* relpath, int is_dir) {
	if (rules == NULL || relpath == NULL)
		return -1;
	int state = -1;
	for (const struct ignore_rule* r = rules->head; r != NULL; r = r->next) {
		if (r->dir_only && !is_dir)
			continue;
		const char* view = rule_view(r, relpath);
		if (view == NULL)
			continue;
		int hit;
		if (r->anchored) {
			hit = glob_match(r->pattern, view);
		} else {
			/* basename match at any depth */
			const char* base = strrchr(view, '/');
			base = base != NULL ? base + 1 : view;
			hit = seg_match(r->pattern, base);
		}
		if (hit)
			state = !r->negated;
	}
	return state;
}

int ipfs_ignore_match(const struct IpfsIgnoreRules* rules, const char* relpath, int is_dir) {
	return ipfs_ignore_match_state(rules, relpath, is_dir) == 1;
}
