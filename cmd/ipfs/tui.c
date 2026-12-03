/* c-ipfs tui — the ipfswatch-style live dashboard (#36).
 *
 * Pure consumer of the daemon's HTTP API: identity, bandwidth (with rate
 * history sparklines), peers, repo stats, DHT size, pubsub hub state.
 * Rendering via the vendored single-header tuibox (thirdparty/tuibox).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <poll.h>
#include <time.h>
#include <dirent.h>
#include <sys/stat.h>
#include <curl/curl.h>

#include "tuibox.h"
#include "ipfs/cmd/ipfs/tui.h"
#include "ipfs/repo/init.h"

#define BW_HISTORY 96

struct tui_state {
	int api_port;
	int daemon_up;
	char peer_id[128];
	char version[64];
	/* bandwidth */
	long long bw_total_in, bw_total_out;
	long long bw_rate_in, bw_rate_out;      /* bytes/sec, from deltas */
	double bw_hist_in[BW_HISTORY];
	double bw_hist_out[BW_HISTORY];
	int bw_hist_len;
	/* peers */
	int peer_count;
	char peers[24][160];
	/* repo / dht */
	long long repo_size;
	long long repo_objects;
	long long dht_peers;
	/* pubsub */
	char pubsub[512];
	time_t last_bw_poll;
};

static struct tui_state S;
static volatile int tui_quit = 0;
static char S_repo_dir[560];

/* ---- tiny HTTP + JSON helpers ----------------------------------------- */

struct http_buf { char data[65536]; size_t len; };

static size_t tui_http_cb(void *ptr, size_t size, size_t nmemb, void *userdata) {
	struct http_buf *b = (struct http_buf *)userdata;
	size_t n = size * nmemb;
	if (b->len + n >= sizeof(b->data))
		n = sizeof(b->data) - b->len - 1;
	memcpy(b->data + b->len, ptr, n);
	b->len += n;
	b->data[b->len] = '\0';
	return size * nmemb;
}

/* POST /api/v0/<cmd> with a short timeout; 1 on HTTP 200 */
static int tui_api(const char *cmd, struct http_buf *out) {
	char url[256];
	snprintf(url, sizeof(url), "http://127.0.0.1:%d/api/v0/%s", S.api_port, cmd);
	CURL *c = curl_easy_init();
	if (c == NULL)
		return 0;
	out->len = 0;
	out->data[0] = '\0';
	curl_easy_setopt(c, CURLOPT_URL, url);
	curl_easy_setopt(c, CURLOPT_POST, 1L);
	curl_easy_setopt(c, CURLOPT_POSTFIELDS, "");
	curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, tui_http_cb);
	curl_easy_setopt(c, CURLOPT_WRITEDATA, out);
	curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, 900L);
	curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, 400L);
	CURLcode rc = curl_easy_perform(c);
	long code = 0;
	curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
	curl_easy_cleanup(c);
	return rc == CURLE_OK && code == 200;
}

/* find "key": <number> in a flat-ish JSON blob */
static long long tui_json_ll(const char *json, const char *key, long long fallback) {
	char pat[64];
	snprintf(pat, sizeof(pat), "\"%s\":", key);
	const char *p = strstr(json, pat);
	if (p == NULL)
		return fallback;
	p += strlen(pat);
	while (*p == ' ') p++;
	return strtoll(p, NULL, 10);
}

static int tui_json_str(const char *json, const char *key, char *out, size_t cap) {
	char pat[64];
	snprintf(pat, sizeof(pat), "\"%s\":", key);
	const char *p = strstr(json, pat);
	if (p == NULL)
		return 0;
	p += strlen(pat);
	while (*p == ' ') p++;
	if (*p != '"')
		return 0;
	p++;
	size_t o = 0;
	while (*p != '\0' && *p != '"' && o + 1 < cap)
		out[o++] = *p++;
	out[o] = '\0';
	return 1;
}

/* ---- refresh ------------------------------------------------------------ */

/* probe candidate API ports (config, kubo-RPC 5011, kubo default 5001) and
 * keep the first that answers; runs while the daemon is down so the TUI
 * recovers on its own when a daemon starts */
static int tui_probe_api(void) {
	int candidates[4];
	int n = 0;
	candidates[n++] = S.api_port;
	if (S.api_port != 5011) candidates[n++] = 5011;
	if (S.api_port != 5001) candidates[n++] = 5001;
	struct http_buf b;
	for (int i = 0; i < n; i++) {
		int save = S.api_port;
		S.api_port = candidates[i];
		if (tui_api("version", &b)) {
			return 1; /* keep the working port */
		}
		S.api_port = save;
	}
	return 0;
}

/* offline fallback: count blocks + bytes straight from <repo>/blockstore
 * (c-ipfs layout: blockstore/<shard>/<shard>/*.data — recurse, depth-capped) */
static void tui_walk_blocks(const char *dir, int depth) {
	if (depth > 4)
		return;
	DIR *d = opendir(dir);
	if (d == NULL)
		return;
	struct dirent *e;
	while ((e = readdir(d)) != NULL) {
		if (e->d_name[0] == '.')
			continue;
		char p[700];
		snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
		struct stat st;
		if (stat(p, &st) != 0)
			continue;
		if (S_ISDIR(st.st_mode)) {
			tui_walk_blocks(p, depth + 1);
		} else {
			size_t nl = strlen(e->d_name);
			if (nl >= 6 && strcmp(e->d_name + nl - 5, ".data") == 0) {
				S.repo_size += (long long)st.st_size;
				S.repo_objects++;
			}
		}
	}
	closedir(d);
}

static void tui_disk_repo_stats(void) {
	static time_t last_walk = 0;
	time_t now = time(NULL);
	if (now - last_walk < 10)
		return; /* 2690+ stats per refresh is wasteful; 10s cache */
	last_walk = now;
	S.repo_size = 0;
	S.repo_objects = 0;
	if (S_repo_dir[0] == '\0')
		return;
	char blocks[600];
	snprintf(blocks, sizeof(blocks), "%s/blockstore", S_repo_dir);
	tui_walk_blocks(blocks, 0);
}

static void tui_refresh(void) {
	struct http_buf b;
	S.daemon_up = tui_api("id", &b);
	if (!S.daemon_up)
		S.daemon_up = tui_probe_api();
	if (!S.daemon_up) {
		snprintf(S.version, sizeof(S.version),
			"no daemon on :%d — start one: c-ipfs daemon", S.api_port);
		S.peer_id[0] = '\0';
		S.peer_count = 0;
		S.dht_peers = 0;
		S.pubsub[0] = '\0';
		tui_disk_repo_stats();
		return;
	}
	tui_json_str(b.data, "ID", S.peer_id, sizeof(S.peer_id));

	if (tui_api("version", &b))
		tui_json_str(b.data, "Version", S.version, sizeof(S.version));

	/* bandwidth: totals from the API, rates from our own deltas */
	if (tui_api("stats/bw", &b)) {
		long long in = tui_json_ll(b.data, "TotalIn", 0);
		long long out = tui_json_ll(b.data, "TotalOut", 0);
		time_t now = time(NULL);
		if (S.last_bw_poll != 0 && now > S.last_bw_poll) {
			double dt = (double)(now - S.last_bw_poll);
			S.bw_rate_in = (long long)((in - S.bw_total_in) / dt);
			S.bw_rate_out = (long long)((out - S.bw_total_out) / dt);
			if (S.bw_rate_in < 0) S.bw_rate_in = 0;
			if (S.bw_rate_out < 0) S.bw_rate_out = 0;
		}
		S.bw_total_in = in;
		S.bw_total_out = out;
		S.last_bw_poll = now;
		if (S.bw_hist_len < BW_HISTORY)
			S.bw_hist_len++;
		memmove(S.bw_hist_in, S.bw_hist_in + 1, (BW_HISTORY - 1) * sizeof(double));
		memmove(S.bw_hist_out, S.bw_hist_out + 1, (BW_HISTORY - 1) * sizeof(double));
		S.bw_hist_in[BW_HISTORY - 1] = (double)S.bw_rate_in;
		S.bw_hist_out[BW_HISTORY - 1] = (double)S.bw_rate_out;
	}

	if (tui_api("swarm/peers?verbosity=0", &b)) {
		/* count "PeerID" occurrences; collect a few addresses */
		S.peer_count = 0;
		const char *p = b.data;
		int slot = 0;
		while ((p = strstr(p, "\"PeerID\":\"")) != NULL && S.peer_count < 100000) {
			S.peer_count++;
			p += 10;
			if (slot < 24) {
				size_t o = 0;
				while (*p != '"' && *p != '\0' && o + 1 < sizeof(S.peers[0]))
					S.peers[slot][o++] = *p++;
				S.peers[slot][o] = '\0';
				slot++;
			}
		}
		for (int i = slot; i < 24; i++)
			S.peers[i][0] = '\0';
	}

	if (tui_api("stats/repo", &b)) {
		S.repo_size = tui_json_ll(b.data, "RepoSize", 0);
		S.repo_objects = tui_json_ll(b.data, "NumObjects", 0);
	}
	if (tui_api("stats/dht", &b))
		S.dht_peers = tui_json_ll(b.data, "Peers", 0);

	if (tui_api("pubsub/ls", &b))
		snprintf(S.pubsub, sizeof(S.pubsub), "%s", b.data);
	else
		S.pubsub[0] = '\0';
}

/* ---- rendering ---------------------------------------------------------- */

static void fmt_bytes(char *out, size_t cap, long long n) {
	if (n > 1024 * 1024 * 1024)
		snprintf(out, cap, "%.2f GB", (double)n / (1024 * 1024 * 1024));
	else if (n > 1024 * 1024)
		snprintf(out, cap, "%.2f MB", (double)n / (1024 * 1024));
	else if (n > 1024)
		snprintf(out, cap, "%.1f KB", (double)n / 1024);
	else
		snprintf(out, cap, "%lld B", n);
}

static const char *SPARK[] = { " ", "▁", "▂", "▃", "▄", "▅", "▆", "▇", "█" };

static void sparkline(char *out, size_t cap, const double *hist, int len) {
	double max = 1.0;
	for (int i = 0; i < len; i++)
		if (hist[i] > max)
			max = hist[i];
	size_t o = 0;
	int start = len > 40 ? len - 40 : 0;
	for (int i = start; i < len && o + 4 < cap; i++) {
		int lvl = (int)(hist[i] * 8.0 / max);
		if (lvl > 8) lvl = 8;
		o += snprintf(out + o, cap - o, "%s", SPARK[lvl]);
	}
	out[o] = '\0';
}

static void draw_header(ui_box_t *b, char *out) {
	(void)b;
	snprintf(out, MAXCACHESIZE, "c-ipfs watch — %s%s%s",
		S.daemon_up ? (S.peer_id[0] ? S.peer_id : "connected") : "",
		S.daemon_up ? "  ·  v" : "",
		S.daemon_up ? S.version : S.version);
}

static void draw_bw(ui_box_t *b, char *out) {
	(void)b;
	char hi[64], ho[64], ri[64], ro[64];
	fmt_bytes(hi, sizeof(hi), S.bw_total_in);
	fmt_bytes(ho, sizeof(ho), S.bw_total_out);
	fmt_bytes(ri, sizeof(ri), S.bw_rate_in);
	fmt_bytes(ro, sizeof(ro), S.bw_rate_out);
	char si[256] = "", so[256] = "";
	sparkline(si, sizeof(si), S.bw_hist_in, S.bw_hist_len);
	sparkline(so, sizeof(so), S.bw_hist_out, S.bw_hist_len);
	snprintf(out, MAXCACHESIZE,
		"bandwidth   in %10s  (%s/s)  %s\n            out %9s  (%s/s)  %s",
		hi, ri, si, ho, ro, so);
}

static void draw_peers(ui_box_t *b, char *out) {
	(void)b;
	size_t o = snprintf(out, MAXCACHESIZE, "peers (%d)", S.peer_count);
	for (int i = 0; i < 6 && S.peers[i][0] != '\0'; i++)
		o += snprintf(out + o, MAXCACHESIZE - o, "\n  %s", S.peers[i]);
	if (S.peer_count > 6)
		snprintf(out + o, MAXCACHESIZE - o, "\n  … %d more", S.peer_count - 6);
}

static void draw_repo(ui_box_t *b, char *out) {
	(void)b;
	char sz[64];
	fmt_bytes(sz, sizeof(sz), S.repo_size);
	snprintf(out, MAXCACHESIZE, "repo   %s in %lld objects\ndht    %lld routing peers",
		sz, S.repo_objects, S.dht_peers);
}

static void draw_pubsub(ui_box_t *b, char *out) {
	(void)b;
	snprintf(out, MAXCACHESIZE, "pubsub  %s", S.pubsub[0] ? S.pubsub : "(no topics)");
}

static void on_quit() {
	tui_quit = 1;
}

int ipfs_tui(int argc, char** argv) {
	(void)argc;
	(void)argv;
	memset(&S, 0, sizeof(S));

	/* API port from the repo config (default 5001) */
	S.api_port = 5001;
	S_repo_dir[0] = '\0';
	char *repo_dir = NULL;
	if (ipfs_repo_get_directory(argc, argv, &repo_dir) && repo_dir != NULL) {
		snprintf(S_repo_dir, sizeof(S_repo_dir), "%s", repo_dir);
		char cfg_path[600];
		snprintf(cfg_path, sizeof(cfg_path), "%s/config", repo_dir);
		FILE *f = fopen(cfg_path, "rb");
		if (f != NULL) {
			char buf[8192];
			size_t n = fread(buf, 1, sizeof(buf) - 1, f);
			fclose(f);
			buf[n] = '\0';
			const char *api = strstr(buf, "\"API\"");
			if (api != NULL) {
				const char *tcp = strstr(api, "/tcp/");
				if (tcp != NULL)
					S.api_port = atoi(tcp + 5);
			}
		}
	}

	curl_easy_init();
	tui_refresh();

	ui_t u;
	ui_new(0, &u);
	/* ptys (script(1), tmux panes at spawn) can report 0x0 — tuibox bounds-
	 * checks every box against the winsize and would draw nothing */
	if (u.ws.ws_col == 0) u.ws.ws_col = 80;
	if (u.ws.ws_row == 0) u.ws.ws_row = 24;
	ui_add(UI_CENTER_X, 1, 60, 1, 0, NULL, 0, draw_header, NULL, NULL, NULL, NULL, &u);
	ui_add(2, 3, 78, 2, 0, NULL, 0, draw_bw, NULL, NULL, NULL, NULL, &u);
	ui_add(2, 6, 78, 8, 0, NULL, 0, draw_peers, NULL, NULL, NULL, NULL, &u);
	ui_add(2, 15, 78, 2, 0, NULL, 0, draw_repo, NULL, NULL, NULL, NULL, &u);
	ui_add(2, 18, 78, 1, 0, NULL, 0, draw_pubsub, NULL, NULL, NULL, NULL, &u);
	ui_text(UI_CENTER_X, 20, "q quit · refreshes every 2s", 0, NULL, NULL, &u);
	ui_key("q", on_quit, &u);
	ui_draw(&u);

	/* poll-based loop: keys handled via tuibox, refresh on a 2s tick */
	while (!tui_quit) {
		struct pollfd pfd = { STDIN_FILENO, POLLIN, 0 };
		int pr = poll(&pfd, 1, 2000);
		if (pr > 0 && (pfd.revents & POLLIN)) {
			char buf[64];
			int n = (int)read(STDIN_FILENO, buf, sizeof(buf));
			if (n <= 0)
				break;
			_ui_update(buf, n, &u);
		} else if (pr == 0) {
			tui_refresh();
			ui_redraw(&u);
		} else {
			break;
		}
	}

	ui_free(&u);
	curl_easy_cleanup(NULL);
	return 1;
}
