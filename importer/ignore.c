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
	/* trim trailing whitespace/CR */
	char buf[1024];
	snprintf(buf, sizeof(buf), "%s", line);
	size_t len = strlen(buf);
	while (len > 0 && (buf[len-1] == '\n' || buf[len-1] == '\r' || buf[len-1] == ' ' || buf[len-1] == '\t'))
		buf[--len] = '\0';
	if (len == 0 || buf[0] == '#')
		return 0;

	struct ignore_rule* r = (struct ignore_rule*)calloc(1, sizeof(*r));
	if (r == NULL)
		return 0;
	const char* p = buf;
	if (*p == '!') {
		r->negated = 1;
		p++;
	}
	if (*p == '\\' && (p[1] == '#' || p[1] == '!'))
		p++; /* escaped leading marker */
	len = strlen(p);
	if (len == 0 || *p == '#') {
		free(r);
		return 0;
	}
	/* kubo's matcher has no gitignore dir-only semantics: a trailing '/'
	 * stays in the pattern, where it matches nothing (relpaths never end
	 * with '/'). Mirrored deliberately for CID parity. */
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

/* glob match within one path segment: * ? and literal chars */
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

int ipfs_ignore_match(const struct IpfsIgnoreRules* rules, const char* relpath, int is_dir) {
	if (rules == NULL || relpath == NULL)
		return 0;
	int ignored = 0;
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
			ignored = !r->negated;
	}
	return ignored;
}
