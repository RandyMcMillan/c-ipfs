/* c-ipfs tui — the ipfswatch-style live dashboard (#36).
 *
 * Pure consumer of the daemon's HTTP API: identity, bandwidth (with rate
 * history sparklines), peers, repo stats, DHT size, pubsub hub state.
 * Rendering via the vendored single-header tuibox (thirdparty/tuibox).
 *
 * FROZEN (PLAN_TUI.md phase 0, ratatui is the flagship): bugfixes only,
 * no new widgets — every widget here is hand-rolled and has no test
 * harness, so growth is unmaintainable by definition. Feature work goes
 * to the rust ratatui TUI (rust/cipfs/src/tui, TestBackend-covered).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <poll.h>
#include <time.h>
#include <dirent.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <curl/curl.h>

#include "tuibox.h"
#include "ipfs/cmd/ipfs/tui.h"
#include "ipfs/repo/init.h"
#include "ipfs/repo/fsrepo/fs_repo.h"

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
	char peers_addr[24][160];
	int peer_sel;
	/* tabs (#43 phase 2): 0 dashboard, 1 peers, 2 pubsub, 3 node */
	int tab;
	/* lifecycle (#43 phase 4): daemon start/stop from the TUI */
	time_t starting_since; /* nonzero while a TUI-spawned daemon boots */
	int confirm_stop;      /* x pressed; awaiting y/n */
	/* continuous layout (#43 phase 5): eased column count for the dashboard */
	int cols_cur;
	int cols_target;
	/* help modal (? key) */
	int show_help;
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
static ui_t *G_U = NULL;
static void tui_rebuild(ui_t *u);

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

/* ---- refresh: curl_multi fan-out + async.h probe chain (#43 phase 3) ----
 *
 * The seven endpoint fetches are a fan-out/fan-in — one CURLM* carries them
 * in parallel and a pending-mask detects completion. The SEQUENTIAL part
 * (probe ladder when the daemon is down: config port → 5011 → 5001) is an
 * async.h stackless coroutine pumped by the same loop. No threads, no
 * blocking calls; the main loop ticks at ~100ms so keys, resize and the
 * starting-daemon countdown stay live while fetches are in flight. */

#include "../../async/async.h"

#define EP_ID 0
#define EP_VERSION 1
#define EP_BW 2
#define EP_PEERS 3
#define EP_REPO 4
#define EP_DHT 5
#define EP_PUBSUB 6
#define EP_COUNT 7
static const char *EP_CMD[EP_COUNT] = {
	"id", "version", "stats/bw", "swarm/peers?verbosity=0",
	"stats/repo", "stats/dht", "pubsub/ls"
};
static CURLM *g_multi = NULL;
static CURL *g_easy[EP_COUNT];
static struct http_buf g_ebuf[EP_COUNT];
static int g_ep_ok[EP_COUNT];
static unsigned g_pending;      /* bit i set while endpoint i is in flight */
static int g_cycle_active;
static int g_data_dirty;        /* a cycle applied fresh data — redraw */

static CURL *tui_easy_new(const char *cmd, int port, struct http_buf *buf) {
	char url[256];
	snprintf(url, sizeof(url), "http://127.0.0.1:%d/api/v0/%s", port, cmd);
	CURL *c = curl_easy_init();
	if (c == NULL)
		return NULL;
	buf->len = 0;
	buf->data[0] = '\0';
	curl_easy_setopt(c, CURLOPT_URL, url);
	curl_easy_setopt(c, CURLOPT_POST, 1L);
	curl_easy_setopt(c, CURLOPT_POSTFIELDS, "");
	curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, tui_http_cb);
	curl_easy_setopt(c, CURLOPT_WRITEDATA, buf);
	curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, 900L);
	curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, 400L);
	curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
	return c;
}

/* offline fallback: real repo numbers via the shared fsrepo walk (10s
 * cache — thousands of stats per refresh is wasteful) */
static void tui_disk_repo_stats(void) {
	static time_t last_walk = 0;
	time_t now = time(NULL);
	if (now - last_walk < 10)
		return;
	last_walk = now;
	S.repo_size = 0;
	S.repo_objects = 0;
	if (S_repo_dir[0] == '\0')
		return;
	ipfs_repo_fsrepo_stat_path(S_repo_dir, &S.repo_size, &S.repo_objects);
}

static void tui_fetch_start(void) {
	if (g_multi == NULL || g_pending != 0 || g_cycle_active)
		return;
	g_cycle_active = 1;
	for (int i = 0; i < EP_COUNT; i++) {
		g_ep_ok[i] = 0;
		g_easy[i] = tui_easy_new(EP_CMD[i], S.api_port, &g_ebuf[i]);
		if (g_easy[i] != NULL && curl_multi_add_handle(g_multi, g_easy[i]) == CURLM_OK)
			g_pending |= 1u << i;
		else if (g_easy[i] != NULL) {
			curl_easy_cleanup(g_easy[i]);
			g_easy[i] = NULL;
		}
	}
	if (g_pending == 0)
		g_cycle_active = 0;
}

/* probe ladder coroutine (sequential: only runs while the daemon is down) */
struct probe_task {
	async_state; /* expands to the unsigned _async_k continuation field */
	int active;
	int idx;
	int ports[3];
	int nports;
	int fetch_done; /* the pump sets this when the probe easy completes */
	int fetch_ok;
	CURL *easy;
	struct http_buf buf;
};
static struct probe_task g_probe;

static void probe_fetch_start(struct probe_task *t) {
	t->fetch_done = 0;
	t->fetch_ok = 0;
	t->easy = tui_easy_new("version", t->ports[t->idx], &t->buf);
	if (t->easy == NULL || curl_multi_add_handle(g_multi, t->easy) != CURLM_OK) {
		if (t->easy != NULL)
			curl_easy_cleanup(t->easy);
		t->easy = NULL;
		t->fetch_done = 1;
	}
}

static async probe_run(struct probe_task *t) {
	async_begin(t);
	for (t->idx = 0; t->idx < t->nports; t->idx++) {
		probe_fetch_start(t);
		await(t->fetch_done);
		if (t->fetch_ok) {
			S.api_port = t->ports[t->idx];
			t->active = 0;
			tui_fetch_start(); /* found a live daemon — full cycle now */
			async_exit;
		}
	}
	t->active = 0;
	async_end(t);
}

static void probe_begin(struct probe_task *t) {
	if (t->active || g_multi == NULL)
		return;
	int cur = S.api_port;
	int n = 0;
	t->ports[n++] = cur;
	if (cur != 5011) t->ports[n++] = 5011;
	if (cur != 5001) t->ports[n++] = 5001;
	t->nports = n;
	t->active = 1;
	async_init(t);
}

/* parse one completed fan-out cycle into S (the old tui_refresh body) */
static void tui_apply(void) {
	S.daemon_up = g_ep_ok[EP_ID];
	if (S.daemon_up)
		S.starting_since = 0; /* a starting daemon arrived */
	if (!S.daemon_up) {
		if (S.starting_since != 0 && time(NULL) - S.starting_since < 30)
			snprintf(S.version, sizeof(S.version),
				"starting daemon… (%ds)", (int)(time(NULL) - S.starting_since));
		else {
			S.starting_since = 0;
			snprintf(S.version, sizeof(S.version),
				"no daemon on :%d — s to start, or: c-ipfs daemon", S.api_port);
		}
		S.peer_id[0] = '\0';
		S.peer_count = 0;
		S.dht_peers = 0;
		S.pubsub[0] = '\0';
		tui_disk_repo_stats();
		probe_begin(&g_probe);
		return;
	}
	tui_json_str(g_ebuf[EP_ID].data, "ID", S.peer_id, sizeof(S.peer_id));

	if (g_ep_ok[EP_VERSION])
		tui_json_str(g_ebuf[EP_VERSION].data, "Version", S.version, sizeof(S.version));

	/* bandwidth: totals from the API, rates from our own deltas */
	if (g_ep_ok[EP_BW]) {
		long long in = tui_json_ll(g_ebuf[EP_BW].data, "TotalIn", 0);
		long long out = tui_json_ll(g_ebuf[EP_BW].data, "TotalOut", 0);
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

	if (g_ep_ok[EP_PEERS]) {
		/* entries are {"Addr":"...","Peer":"...",...} — collect id+addr
		 * pairs (kubo field names) for the master/detail peers tab */
		S.peer_count = 0;
		const char *p = g_ebuf[EP_PEERS].data;
		int slot = 0;
		while ((p = strstr(p, "\"Addr\":\"")) != NULL && S.peer_count < 100000) {
			p += 8;
			char addr[160];
			size_t ao = 0;
			while (*p != '"' && *p != '\0' && ao + 1 < sizeof(addr))
				addr[ao++] = *p++;
			addr[ao] = '\0';
			const char *pp = strstr(p, "\"Peer\":\"");
			if (pp == NULL)
				break;
			pp += 8;
			S.peer_count++;
			if (slot < 24) {
				size_t o = 0;
				while (*pp != '"' && *pp != '\0' && o + 1 < sizeof(S.peers[0]))
					S.peers[slot][o++] = *pp++;
				S.peers[slot][o] = '\0';
				snprintf(S.peers_addr[slot], sizeof(S.peers_addr[0]), "%s",
					addr[0] ? addr : "(v2 session)");
				slot++;
			}
			p = pp;
		}
		for (int i = slot; i < 24; i++) {
			S.peers[i][0] = '\0';
			S.peers_addr[i][0] = '\0';
		}
		if (S.peer_sel >= slot)
			S.peer_sel = slot > 0 ? slot - 1 : 0;
	}

	if (g_ep_ok[EP_REPO]) {
		S.repo_size = tui_json_ll(g_ebuf[EP_REPO].data, "RepoSize", 0);
		S.repo_objects = tui_json_ll(g_ebuf[EP_REPO].data, "NumObjects", 0);
	}
	if (g_ep_ok[EP_DHT])
		S.dht_peers = tui_json_ll(g_ebuf[EP_DHT].data, "Peers", 0);

	if (g_ep_ok[EP_PUBSUB]) {
		/* {"Topics":["a","b"]} -> "a, b"; empty -> "(no topics)" */
		const char *p = strstr(g_ebuf[EP_PUBSUB].data, "\"Topics\":[");
		S.pubsub[0] = '\0';
		if (p != NULL) {
			p += 11;
			size_t off = 0;
			while (*p != '\0' && *p != ']' && off < sizeof(S.pubsub) - 4) {
				if (*p == '"') {
					const char *end = strchr(p + 1, '"');
					if (end == NULL)
						break;
					if (off > 0)
						off += snprintf(S.pubsub + off, sizeof(S.pubsub) - off, ", ");
					off += snprintf(S.pubsub + off, sizeof(S.pubsub) - off, "%.*s",
						(int)(end - p - 1), p + 1);
					p = end + 1;
				} else {
					p++;
				}
			}
		}
		if (S.pubsub[0] == '\0')
			snprintf(S.pubsub, sizeof(S.pubsub), "(no topics)");
	} else {
		S.pubsub[0] = '\0';
	}
}

/* drive curl_multi; deliver completions to the endpoint slots or the probe
 * coroutine; apply the cycle when the fan-in completes */
static void tui_pump(void) {
	if (g_multi == NULL)
		return;
	int running = 0;
	curl_multi_perform(g_multi, &running);
	int msgs = 0;
	CURLMsg *m;
	while ((m = curl_multi_info_read(g_multi, &msgs)) != NULL) {
		if (m->msg != CURLMSG_DONE)
			continue;
		CURL *e = m->easy_handle;
		long code = 0;
		curl_easy_getinfo(e, CURLINFO_RESPONSE_CODE, &code);
		int ok = (m->data.result == CURLE_OK && code == 200);
		curl_multi_remove_handle(g_multi, e);
		curl_easy_cleanup(e);
		if (g_probe.active && e == g_probe.easy) {
			g_probe.easy = NULL;
			g_probe.fetch_ok = ok;
			g_probe.fetch_done = 1;
			continue;
		}
		for (int i = 0; i < EP_COUNT; i++) {
			if (g_easy[i] == e) {
				g_easy[i] = NULL;
				g_ep_ok[i] = ok;
				g_pending &= ~(1u << i);
				break;
			}
		}
	}
	if (g_probe.active)
		probe_run(&g_probe);
	if (g_cycle_active && g_pending == 0) {
		g_cycle_active = 0;
		tui_apply();
		g_data_dirty = 1;
	}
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
	if (S.show_help) { /* q closes the modal first */
		S.show_help = 0;
		if (G_U != NULL)
			tui_rebuild(G_U);
		return;
	}
	tui_quit = 1;
}

static void on_help_toggle(void) {
	S.show_help = !S.show_help;
	if (G_U != NULL)
		tui_rebuild(G_U);
}

static void tui_goto_tab(int tab) {
	S.tab = tab;
	S.show_help = 0;
	if (G_U != NULL) {
		printf("\x1b[0m\x1b[2J");
		tui_rebuild(G_U);
	}
}

static void on_tab_1(void) { tui_goto_tab(0); }
static void on_tab_2(void) { tui_goto_tab(1); }
static void on_tab_3(void) { tui_goto_tab(2); }
static void on_tab_4(void) { tui_goto_tab(3); }

static void draw_help(ui_box_t *b, char *out) {
	(void)b;
	snprintf(out, MAXCACHESIZE,
		"key commands\n\n"
		"  h/l, <-/->   switch tabs (window transitions)\n"
		"  1-4          jump to Dashboard / Peers / PubSub / Node\n"
		"  tab / S-tab  next / previous tab\n"
		"  j/k, dn/up   select a peer (Peers tab)\n"
		"  s            start the daemon (when none is running)\n"
		"  x            stop the daemon (asks y/n)\n"
		"  ?            this help (q or ? closes)\n"
		"  q            quit (closes help first; a running daemon is left alone)\n\n"
		"the dashboard reflows as the terminal resizes; the third column\n"
		"slides in past ~115 columns (ReLU-gated continuous layout).");
}

/* ---- lifecycle: start/stop the node from the TUI (#43 phase 4) --------- */

#include <signal.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

/* path of the running binary (for re-exec as "daemon") */
static int tui_self_exe(char *out, size_t cap) {
#ifdef __APPLE__
	uint32_t n = (uint32_t)cap;
	if (_NSGetExecutablePath(out, &n) != 0)
		return -1;
	return 0;
#else
	ssize_t r = readlink("/proc/self/exe", out, cap - 1);
	if (r <= 0)
		return -1;
	out[r] = '\0';
	return 0;
#endif
}

static void on_start_daemon(void) {
	if (S.daemon_up || S.starting_since != 0)
		return;
	char exe[1024];
	if (tui_self_exe(exe, sizeof(exe)) != 0)
		return;
	pid_t pid = fork();
	if (pid == 0) {
		setsid();
		int devnull = open("/dev/null", O_RDWR);
		if (devnull >= 0) {
			dup2(devnull, STDIN_FILENO);
			dup2(devnull, STDOUT_FILENO);
			dup2(devnull, STDERR_FILENO);
		}
		execl(exe, exe, "daemon", (char*)NULL);
		_exit(127);
	}
	if (pid > 0)
		S.starting_since = time(NULL); /* probe chain notices when it's up */
	if (G_U != NULL)
		ui_redraw(G_U);
}

static void on_stop_key(void) {
	if (!S.daemon_up)
		return;
	S.confirm_stop = 1;
	if (G_U != NULL)
		ui_redraw(G_U);
}

static void on_confirm_yes(void) {
	if (!S.confirm_stop)
		return;
	S.confirm_stop = 0;
	struct http_buf b;
	tui_api("shutdown", &b); /* daemon exits; probe chain flips us offline */
	if (G_U != NULL)
		ui_redraw(G_U);
}

static void on_confirm_no(void) {
	if (!S.confirm_stop)
		return;
	S.confirm_stop = 0;
	if (G_U != NULL)
		ui_redraw(G_U);
}

/* ---- tabs + master/detail (#43 phase 2) -------------------------------- */

static const char *TABS[] = { "Dashboard", "Peers", "PubSub", "Node" };
#define TUI_TABS 4

static void draw_tabbar(ui_box_t *b, char *out) {
	(void)b;
	size_t o = 0;
	for (int i = 0; i < TUI_TABS; i++)
		o += snprintf(out + o, MAXCACHESIZE - o, "%s %s%s%s",
			i == S.tab ? "[" : " ", TABS[i], i == S.tab ? "]" : " ",
			i + 1 < TUI_TABS ? " " : "");
}

static void draw_status(ui_box_t *b, char *out) {
	(void)b;
	if (S.confirm_stop)
		snprintf(out, MAXCACHESIZE, "stop daemon? y/n");
	else if (!S.daemon_up && S.starting_since != 0)
		snprintf(out, MAXCACHESIZE, "waiting for the daemon to come up…");
	else
		out[0] = '\0';
}

static void draw_peer_list(ui_box_t *b, char *out) {
	size_t o = snprintf(out, MAXCACHESIZE, "peers (%d)\n", S.peer_count);
	int visible = b->h - 2;
	if (visible < 1) visible = 1;
	int start = 0;
	if (S.peer_sel >= visible)
		start = S.peer_sel - visible + 1;
	int shown = 0;
	for (int i = start; i < 24 && S.peers[i][0] != '\0' && shown < visible; i++, shown++)
		o += snprintf(out + o, MAXCACHESIZE - o, "%s %s\n",
			i == S.peer_sel ? ">" : " ", S.peers[i]);
	if (S.peer_count == 0)
		snprintf(out + o, MAXCACHESIZE - o, "  (none)");
}

static void draw_peer_detail(ui_box_t *b, char *out) {
	(void)b;
	if (S.peers[S.peer_sel][0] == '\0') {
		snprintf(out, MAXCACHESIZE, "peer detail\n\n  (no peer selected)");
		return;
	}
	snprintf(out, MAXCACHESIZE, "peer detail\n\n  id    %s\n  addr  %s\n  sel   %d of %d",
		S.peers[S.peer_sel], S.peers_addr[S.peer_sel], S.peer_sel + 1,
		S.peer_count < 24 ? S.peer_count : 24);
}

static void draw_topics(ui_box_t *b, char *out) {
	(void)b;
	if (S.pubsub[0] == '\0' || strcmp(S.pubsub, "(no topics)") == 0) {
		snprintf(out, MAXCACHESIZE, "pubsub topics\n\n  (no topics)");
		return;
	}
	/* S.pubsub is "a, b, c" — one topic per line */
	size_t o = snprintf(out, MAXCACHESIZE, "pubsub topics\n\n");
	char buf[512];
	snprintf(buf, sizeof(buf), "%s", S.pubsub);
	char *save = NULL;
	for (char *t = strtok_r(buf, ",", &save); t != NULL; t = strtok_r(NULL, ",", &save)) {
		while (*t == ' ') t++;
		o += snprintf(out + o, MAXCACHESIZE - o, "  %s\n", t);
	}
}

static void draw_node(ui_box_t *b, char *out) {
	(void)b;
	char sz[64], hi[64], ho[64];
	fmt_bytes(sz, sizeof(sz), S.repo_size);
	fmt_bytes(hi, sizeof(hi), S.bw_total_in);
	fmt_bytes(ho, sizeof(ho), S.bw_total_out);
	snprintf(out, MAXCACHESIZE,
		"node\n\n  version   %s\n  api       127.0.0.1:%d\n  repo      %s\n"
		"  objects   %lld (%s)\n  dht       %lld routing peers\n"
		"  bw total  in %s / out %s\n  state     %s",
		S.daemon_up ? S.version : "-", S.api_port,
		S_repo_dir[0] ? S_repo_dir : "-",
		S.repo_objects, sz, S.dht_peers, hi, ho,
		S.daemon_up ? "connected" : "no daemon");
}

static void on_tab_next(void) {
	S.tab = (S.tab + 1) % TUI_TABS;
	if (G_U != NULL) {
		printf("\x1b[0m\x1b[2J");
		tui_rebuild(G_U);
	}
}

static void on_tab_prev(void) {
	S.tab = (S.tab + TUI_TABS - 1) % TUI_TABS;
	if (G_U != NULL) {
		printf("\x1b[0m\x1b[2J");
		tui_rebuild(G_U);
	}
}

static void on_sel_next(void) {
	int n = S.peer_count < 24 ? S.peer_count : 24;
	if (n > 0 && S.peer_sel < n - 1)
		S.peer_sel++;
	if (G_U != NULL)
		ui_redraw(G_U);
}

static void on_sel_prev(void) {
	if (S.peer_sel > 0)
		S.peer_sel--;
	if (G_U != NULL)
		ui_redraw(G_U);
}

/* ReLU-gated continuous layout (#43 phase 5, ratatui-relu pattern):
 * relu01 is the soft 0→1 gate; mix() multiplexes sizes through it. The
 * dashboard's third column slides in as the terminal widens past ~115 cols
 * instead of popping at a hard breakpoint, and resizes ease via
 * S.cols_cur → S.cols_target on the 100ms tick. */
static double relu01(double x) {
	return x < 0.0 ? 0.0 : (x > 1.0 ? 1.0 : x);
}

static int mixi(int a, int b, double g) {
	return (int)((double)a + ((double)b - (double)a) * g + 0.5);
}

/* (Re)build all boxes for the current tab + eased terminal size (#43). */
static void tui_layout(ui_t *u) {
	int cols = S.cols_cur > 0 ? S.cols_cur : u->ws.ws_col;
	int rows = u->ws.ws_row;
	ui_add(2, 1, 60, 1, 0, NULL, 0, draw_tabbar, NULL, NULL, NULL, NULL, u);
	ui_add(UI_CENTER_X, 2, 60, 1, 0, NULL, 0, draw_header, NULL, NULL, NULL, NULL, u);
	ui_add(UI_CENTER_X, rows - 1, 60, 1, 0, NULL, 0, draw_status, NULL, NULL, NULL, NULL, u);

	if (S.show_help) { /* ? modal: help replaces the tab content */
		ui_add(2, 4, cols > 84 ? cols - 4 : 80, rows - 7, 0, NULL, 0, draw_help, NULL, NULL, NULL, NULL, u);
		ui_text(UI_CENTER_X, rows - 2, "? or q closes help", 0, NULL, NULL, u);
		ui_key("q", on_quit, u);
		ui_key("?", on_help_toggle, u);
		return;
	}

	if (S.tab == 1) { /* Peers: master list + detail */
		if (cols >= 100) {
			int w = (cols - 6) / 2;
			ui_add(2, 3, w, rows - 6, 0, NULL, 0, draw_peer_list, NULL, NULL, NULL, NULL, u);
			ui_add(4 + w, 3, w, rows - 6, 0, NULL, 0, draw_peer_detail, NULL, NULL, NULL, NULL, u);
		} else {
			ui_add(2, 3, 76, (rows - 6) / 2, 0, NULL, 0, draw_peer_list, NULL, NULL, NULL, NULL, u);
			ui_add(2, 4 + (rows - 6) / 2, 76, (rows - 6) / 2, 0, NULL, 0, draw_peer_detail, NULL, NULL, NULL, NULL, u);
		}
		ui_text(UI_CENTER_X, rows - 2, "h/l tabs · j/k select · ? help · q quit", 0, NULL, NULL, u);
	} else if (S.tab == 2) { /* PubSub */
		ui_add(2, 3, cols > 80 ? cols - 4 : 76, rows - 6, 0, NULL, 0, draw_topics, NULL, NULL, NULL, NULL, u);
		ui_text(UI_CENTER_X, rows - 2, "h/l tabs · s/x node · ? help · q quit", 0, NULL, NULL, u);
	} else if (S.tab == 3) { /* Node */
		ui_add(2, 3, cols > 80 ? cols - 4 : 76, rows - 6, 0, NULL, 0, draw_node, NULL, NULL, NULL, NULL, u);
		ui_text(UI_CENTER_X, rows - 2, "h/l tabs · s/x node · ? help · q quit", 0, NULL, NULL, u);
	} else if (cols >= 100) {
		/* continuous 2→3 column morph (#43 phase 5): the third column's
		 * width and position are ReLU-gated on the width past ~115 cols,
		 * so widening the terminal slides repo/pubsub from under the
		 * bandwidth panel into their own column instead of popping */
		double g3 = relu01(((double)cols - 115.0) / 30.0);
		int w3 = (int)(((double)(cols - 8) / 3.0) * g3 + 0.5);
		if (w3 < 24)
			w3 = 0;
		int w12 = (cols - 8 - (w3 > 0 ? w3 + 4 : 0)) / 2;
		ui_add(2, 3, w12, 2, 0, NULL, 0, draw_bw, NULL, NULL, NULL, NULL, u);
		ui_add(4 + w12, 3, w12, 10, 0, NULL, 0, draw_peers, NULL, NULL, NULL, NULL, u);
		int x3 = mixi(2, 6 + 2 * w12, g3);
		int y3 = mixi(14, 3, g3);
		int w3eff = w3 > 0 ? w3 : w12;
		ui_add(x3, y3, w3eff, 2, 0, NULL, 0, draw_repo, NULL, NULL, NULL, NULL, u);
		ui_add(x3, y3 + 3, w3eff, 1, 0, NULL, 0, draw_pubsub, NULL, NULL, NULL, NULL, u);
		ui_text(UI_CENTER_X, mixi(19, 14, g3), "h/l tabs · s/x node · ? help · q quit", 0, NULL, NULL, u);
	} else {
		ui_add(2, 3, 78, 2, 0, NULL, 0, draw_bw, NULL, NULL, NULL, NULL, u);
		ui_add(2, 6, 78, 8, 0, NULL, 0, draw_peers, NULL, NULL, NULL, NULL, u);
		ui_add(2, 15, 78, 2, 0, NULL, 0, draw_repo, NULL, NULL, NULL, NULL, u);
		ui_add(2, 18, 78, 1, 0, NULL, 0, draw_pubsub, NULL, NULL, NULL, NULL, u);
		ui_text(UI_CENTER_X, 20, "h/l tabs · s/x node · ? help · q quit", 0, NULL, NULL, u);
	}
	ui_key("q", on_quit, u);
	ui_key("?", on_help_toggle, u);
	ui_key("h", on_tab_prev, u);
	ui_key("l", on_tab_next, u);
	ui_key("\x1b[D", on_tab_prev, u); /* left arrow */
	ui_key("\x1b[C", on_tab_next, u); /* right arrow */
	ui_key("\t", on_tab_next, u);     /* tab */
	ui_key("\x1b[Z", on_tab_prev, u); /* shift-tab */
	ui_key("1", on_tab_1, u);
	ui_key("2", on_tab_2, u);
	ui_key("3", on_tab_3, u);
	ui_key("4", on_tab_4, u);
	ui_key("j", on_sel_next, u);
	ui_key("k", on_sel_prev, u);
	ui_key("\x1b[B", on_sel_next, u); /* down arrow */
	ui_key("\x1b[A", on_sel_prev, u); /* up arrow */
	ui_key("s", on_start_daemon, u);
	ui_key("x", on_stop_key, u);
	ui_key("y", on_confirm_yes, u);
	ui_key("n", on_confirm_no, u);
}

/* fresh winsize; on change updates u->ws and the eased-layout target.
 * Rows apply immediately (returns 1 → caller rebuilds); column changes
 * ease through S.cols_cur on the tick. */
static int tui_check_resize(ui_t *u) {
	struct winsize ws;
	if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0)
		return 0;
	if (ws.ws_col == 0) ws.ws_col = 80;
	if (ws.ws_row == 0) ws.ws_row = 24;
	if (ws.ws_col == u->ws.ws_col && ws.ws_row == u->ws.ws_row)
		return 0;
	int rows_changed = ws.ws_row != u->ws.ws_row;
	u->ws = ws;
	S.cols_target = ws.ws_col;
	if (S.cols_cur == 0)
		S.cols_cur = ws.ws_col;
	return rows_changed;
}

/* tear down + rebuild the UI in place (resize, tab switch) */
static void tui_rebuild(ui_t *u) {
	struct winsize keep = u->ws;
	ui_free(u);
	ui_new(0, u);
	u->ws = keep;
	if (u->ws.ws_col == 0) u->ws.ws_col = 80;
	if (u->ws.ws_row == 0) u->ws.ws_row = 24;
	tui_layout(u);
	ui_draw(u);
}

static int tui_help(void) {
	printf(
"c-ipfs tui — live node dashboard — #43\n"
"\n"
"USAGE\n"
"  c-ipfs tui [--help]\n"
"\n"
"  Pure consumer of the local daemon's HTTP API (port from the repo\n"
"  config, probing 5011/5001 as fallbacks). Fully independent of the\n"
"  daemon lifecycle: runs with no daemon (on-disk repo stats), recovers\n"
"  when one starts, and can start/stop the node itself.\n"
"\n"
"TABS (h/l or left/right arrows to switch)\n"
"  Dashboard   bandwidth totals+rates+sparklines, peers, repo, dht, pubsub\n"
"              (three-column layout slides in as the terminal widens)\n"
"  Peers       master/detail: peer list with selection + id/addr detail\n"
"  PubSub      subscribed gossipsub topics\n"
"  Node        version, api endpoint, repo path, object counts, bw totals\n"
"\n"
"KEYS\n"
"  h/l, <-/->  switch tabs\n"
"  j/k, dn/up  select a peer (Peers tab)\n"
"  s           start the daemon (when none is running)\n"
"  x           stop the daemon (asks y/n)\n"
"  q           quit (a running daemon is left alone)\n"
"\n"
"ENVIRONMENT\n"
"  IPFS_PATH   repo to watch (default ~/.c-ipfs)\n"
"\n"
"EXAMPLES\n"
"  c-ipfs daemon\n"
"  c-ipfs tui\n");
	return 1;
}

int ipfs_tui(int argc, char** argv) {
	(void)argc;
	(void)argv;
	for (int i = 1; i < argc; i++)
		if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0)
			return tui_help();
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
	g_multi = curl_multi_init();
	tui_fetch_start(); /* first cycle; data lands within ~100-400ms */

	ui_t u;
	ui_new(0, &u);
	/* ptys (script(1), tmux panes at spawn) can report 0x0 — tuibox bounds-
	 * checks every box against the winsize and would draw nothing */
	if (u.ws.ws_col == 0) u.ws.ws_col = 80;
	if (u.ws.ws_row == 0) u.ws.ws_row = 24;
	G_U = &u;
	S.cols_cur = S.cols_target = u.ws.ws_col;
	tui_layout(&u);
	ui_draw(&u);

	/* ~100ms loop: keys + resize stay live while fetches are in flight;
	 * a new fan-out cycle starts every 2s; redraw only on fresh data, the
	 * starting-daemon countdown tick, keys, or resize */
	time_t last_cycle = time(NULL);
	time_t last_countdown = 0;
	while (!tui_quit) {
		struct pollfd pfd = { STDIN_FILENO, POLLIN, 0 };
		int pr = poll(&pfd, 1, 100);
		if (tui_check_resize(&u))
			tui_rebuild(&u);
		if (pr > 0 && (pfd.revents & POLLIN)) {
			char buf[64];
			int n = (int)read(STDIN_FILENO, buf, sizeof(buf));
			if (n <= 0)
				break;
			_ui_update(buf, n, &u);
		} else if (pr < 0) {
			break;
		}
		tui_pump();
		/* eased column resize: step cols_cur toward the target (~4 ticks
		 * for a typical drag), rebuilding as it moves — the ReLU-gated
		 * dashboard geometry turns this into a slide */
		if (S.cols_target > 0 && S.cols_cur != S.cols_target) {
			int d = S.cols_target - S.cols_cur;
			int step = d / 4;
			if (step == 0)
				step = d > 0 ? 1 : -1;
			S.cols_cur += step;
			tui_rebuild(&u);
		}
		time_t now = time(NULL);
		if (now - last_cycle >= 2 && !g_cycle_active && !g_probe.active) {
			tui_fetch_start();
			last_cycle = now;
		}
		/* the starting-daemon countdown text changes every second */
		if (!S.daemon_up && S.starting_since != 0 && now != last_countdown) {
			last_countdown = now;
			g_data_dirty = 1;
		}
		if (g_data_dirty) {
			g_data_dirty = 0;
			ui_redraw(&u);
		}
	}

	G_U = NULL;
	ui_free(&u);
	if (g_multi != NULL)
		curl_multi_cleanup(g_multi);
	curl_easy_cleanup(NULL);
	return 1;
}
