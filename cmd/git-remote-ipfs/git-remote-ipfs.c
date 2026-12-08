/* git-remote-ipfs — git remote helper for ipfs:// and ipns:// URLs.
 *
 * HOW GIT USES THIS
 *   `git clone/fetch/push ipfs://<cid>` or `ipns://<name>` makes git spawn
 *   `git-remote-<scheme> <remote-name> <url>` on PATH and speak the git
 *   remote-helper protocol on our stdio. We advertise a single capability,
 *   "connect": after materializing a local bare repo from a git bundle
 *   fetched over IPFS, we relay git-upload-pack (fetch) or
 *   git-receive-pack (push) pkt-line streams bidirectionally.
 *
 * URL FORMS
 *   ipfs://<cid>          immutable; fetch only. <cid> is a git bundle
 *                         file, or a unixfs dir containing repo.bundle
 *                         (resolved via `c-ipfs ls` + entry cat).
 *   ipns://<name>         mutable; resolve via `c-ipfs name resolve`,
 *                         then as ipfs://. Push is accepted: after
 *                         receive-pack succeeds we re-bundle the bare
 *                         repo, `c-ipfs add` it, and
 *                         `c-ipfs name publish` the new CID.
 *
 * SNAPSHOT SEMANTICS (same as git-remote-gnostr)
 *   Every fetch re-resolves the name and re-fetches the whole bundle; fine
 *   for CI/submodules and repos up to a few hundred MB. Push re-publishes
 *   a fresh bundle CID (last-writer-wins; concurrent pushes race and the
 *   later publish wins).
 *
 * REQUIREMENTS
 *   - `git` on PATH.
 *   - `c-ipfs` CLI on PATH (override with CIPFS env) backed by a running
 *     daemon (add/cat/ls/name are daemon-backed). IPFS_PATH honored.
 *   - one-time: git config --global protocol.ipfs.allow always
 *                git config --global protocol.ipns.allow always
 *     (git refuses unknown schemes otherwise; submodules need it too.)
 *
 * ENV
 *   CIPFS                   c-ipfs binary name/path (default "c-ipfs")
 *   GIT_IPFS_RESOLVE_TRIES  ipns resolve attempts, 2s apart (default 6)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <pthread.h>

#define DEFAULT_TRIES 6

static const char* cipfs_bin(void) {
    const char* b = getenv("CIPFS");
    return (b && b[0]) ? b : "c-ipfs";
}

static void die(const char* msg) {
    fprintf(stderr, "git-remote-ipfs: %s\n", msg);
    exit(1);
}

/* ---- command-phase line reader over raw fd (no stdio buffering; any
 * bytes read past the final command line belong to the pkt-line relay and
 * must be handed to the child). ---- */
static unsigned char pre_buf[8192];
static size_t pre_len = 0;

static ssize_t read_line(int fd, char* out, size_t cap) {
    for (;;) {
        unsigned char* nl = memchr(pre_buf, '\n', pre_len);
        if (nl) {
            size_t n = (size_t)(nl - pre_buf);
            if (n >= cap)
                n = cap - 1;
            memcpy(out, pre_buf, n);
            out[n] = 0;
            size_t used = n + 1; /* cap-truncation keeps it in-buffer; drop the newline too */
            if (used > pre_len)
                used = pre_len;
            memmove(pre_buf, pre_buf + used, pre_len - used);
            pre_len -= used;
            return (ssize_t)n;
        }
        if (pre_len >= sizeof(pre_buf))
            die("command line too long");
        ssize_t r = read(fd, pre_buf + pre_len, sizeof(pre_buf) - pre_len);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            die(strerror(errno));
        }
        if (r == 0) {
            if (pre_len == 0)
                return 0;
            size_t n = pre_len < cap - 1 ? pre_len : cap - 1;
            memcpy(out, pre_buf, n);
            out[n] = 0;
            pre_len = 0;
            return (ssize_t)n;
        }
        pre_len += (size_t)r;
    }
}

/* ---- subprocess helpers ---- */
struct sink { char* buf; size_t cap; };

static int run_capture(char* const argv[], struct sink* out) {
    int pfd[2];
    if (pipe(pfd) != 0)
        die("pipe failed");
    pid_t pid = fork();
    if (pid < 0)
        die("fork failed");
    if (pid == 0) {
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[0]);
        close(pfd[1]);
        execvp(argv[0], argv);
        fprintf(stderr, "git-remote-ipfs: exec %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    close(pfd[1]);
    size_t total = 0;
    if (out && out->buf && out->cap > 1) {
        for (;;) {
            ssize_t r = read(pfd[0], out->buf + total, out->cap - 1 - total);
            if (r < 0) {
                if (errno == EINTR)
                    continue;
                break;
            }
            if (r == 0)
                break;
            total += (size_t)r;
            if (total >= out->cap - 1)
                break;
        }
    }
    out->buf[total] = 0;
    close(pfd[0]);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
        ;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}

static int run_simple(char* const argv[]) {
    pid_t pid = fork();
    if (pid < 0)
        die("fork failed");
    if (pid == 0) {
        execvp(argv[0], argv);
        fprintf(stderr, "git-remote-ipfs: exec %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
        ;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}

/* pump fd -> fd until EOF or error */
static void pump_fd(int from, int to) {
    char buf[65536];
    for (;;) {
        ssize_t r = read(from, buf, sizeof(buf));
        if (r < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (r == 0)
            break;
        size_t off = 0;
        while (off < (size_t)r) {
            ssize_t w = write(to, buf + off, (size_t)r - off);
            if (w < 0) {
                if (errno == EINTR)
                    continue;
                return;
            }
            off += (size_t)w;
        }
    }
}

static void* pump_thread(void* p) {
    int* fds = (int*)p;
    pump_fd(fds[0], fds[1]);
    free(p);
    return NULL;
}

/* Relay our stdio <-> the git service child. The child exits at end of
 * protocol (upload-pack exits after the pack; receive-pack exits after
 * reporting results), which EOFs its stdout and ends our pump; a thread
 * blocked on stdin is killed by process exit. Returns child exit status. */
static int relay_service(char* const argv[]) {
    int to_child[2], from_child[2];
    if (pipe(to_child) != 0 || pipe(from_child) != 0)
        die("pipe failed");
    pid_t pid = fork();
    if (pid < 0)
        die("fork failed");
    if (pid == 0) {
        dup2(to_child[0], STDIN_FILENO);
        dup2(from_child[1], STDOUT_FILENO);
        close(to_child[0]);
        close(to_child[1]);
        close(from_child[0]);
        close(from_child[1]);
        execvp(argv[0], argv);
        fprintf(stderr, "git-remote-ipfs: exec %s: %s\n", argv[0], strerror(errno));
        _exit(127);
    }
    close(to_child[0]);
    close(from_child[1]);

    /* stdin pump thread */
    int* tp = malloc(2 * sizeof(int));
    tp[0] = STDIN_FILENO;
    tp[1] = to_child[1];
    pthread_t tid;
    if (pthread_create(&tid, NULL, pump_thread, tp) != 0)
        die("pthread_create failed");
    pthread_detach(tid);

    /* main thread pumps child -> our stdout; ends when the child exits */
    pump_fd(from_child[0], STDOUT_FILENO);
    close(from_child[0]);
    /* child stdout EOF also means it closed its stdin side; nothing more
     * to write — close ours so a lingering stdin pump can't hold a fd */
    close(to_child[1]);

    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
        ;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}

/* ---- IPFS materialization ---- */

/* fetch <cid> via c-ipfs cat into path. Returns 1 with non-empty file. */
static int cat_to_file(const char* cid, const char* path) {
    char cmd[1500];
    snprintf(cmd, sizeof(cmd), "exec %s cat '%s' > '%s' 2>/dev/null", cipfs_bin(), cid, path);
    char* argv[] = { "/bin/sh", "-c", cmd, NULL };
    struct sink sk = { NULL, 0 };
    /* discard stdout capture: the redirect owns it */
    char junk[64];
    sk.buf = junk;
    sk.cap = sizeof(junk);
    if (run_capture(argv, &sk) != 0)
        return 0;
    struct stat st;
    return stat(path, &st) == 0 && st.st_size > 0;
}

/* true when buf looks like a git bundle (magic: "# v2 git bundle" / v3) */
static int looks_like_bundle(const char* path) {
    FILE* f = fopen(path, "rb");
    if (f == NULL)
        return 0;
    char head[32] = {0};
    size_t n = fread(head, 1, sizeof(head) - 1, f);
    fclose(f);
    return n > 10 && strncmp(head, "# v", 3) == 0 && strstr(head, "git bundle") != NULL;
}

/* the root cid is a directory: c-ipfs ls -> kubo JSON Links -> find the
 * named entry's Hash -> cat it. Order-tolerant strstr scan. */
static int fetch_bundle_from_dir(const char* cid, const char* entry, const char* path) {
    char out[65536];
    struct sink sk = { out, sizeof(out) };
    char* argv[] = { (char*)cipfs_bin(), "ls", (char*)cid, NULL };
    if (run_capture(argv, &sk) != 0)
        return 0;
    char needle[128];
    snprintf(needle, sizeof(needle), "\"Name\":\"%s\"", entry);
    char* p = strstr(out, needle);
    if (p == NULL) {
        /* tolerate spaces after ':' */
        snprintf(needle, sizeof(needle), "\"Name\": \"%s\"", entry);
        p = strstr(out, needle);
        if (p == NULL)
            return 0;
    }
    p = strstr(p, "\"Hash\"");
    if (p == NULL)
        return 0;
    p = strchr(p, ':');
    if (p == NULL)
        return 0;
    p++;
    while (*p == ' ' || *p == '\t')
        p++;
    if (*p != '"')
        return 0;
    p++;
    char hash[128];
    size_t i = 0;
    while (p[0] && p[0] != '"' && i < sizeof(hash) - 1)
        hash[i++] = *p++;
    hash[i] = 0;
    if (i == 0)
        return 0;
    return cat_to_file(hash, path);
}

static void write_all(int fd, const char* s, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(fd, s + off, n - off);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return;
        }
        off += (size_t)w;
    }
}

/* extract the CID from `c-ipfs add` output: kubo shape is
 * "added <cid> <path>" (hash = 2nd token); unknown shapes fall back to
 * the last whitespace token of the last non-empty line. */
static void parse_cid_from_add(const char* out, char* cid, size_t cap) {
    const char* end = out + strlen(out);
    while (end > out && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t'))
        end--;
    const char* line_start = end;
    while (line_start > out && line_start[-1] != '\n')
        line_start--;
    /* tokenize the last line */
    char line[4096];
    size_t ln = (size_t)(end - line_start);
    if (ln >= sizeof(line))
        ln = sizeof(line) - 1;
    memcpy(line, line_start, ln);
    line[ln] = 0;
    char* tok[8];
    int nt = 0;
    for (char* s = strtok(line, " \t"); s && nt < 8; s = strtok(NULL, " \t"))
        tok[nt++] = s;
    if (nt >= 2 && strcmp(tok[0], "added") == 0) {
        snprintf(cid, cap, "%s", tok[1]);
        return;
    }
    if (nt >= 1) {
        snprintf(cid, cap, "%s", tok[nt - 1]);
        return;
    }
    cid[0] = 0;
}

int main(int argc, char** argv) {
    (void)argc;
    setvbuf(stdout, NULL, _IONBF, 0);
    signal(SIGPIPE, SIG_IGN);

    /* git invokes transports with repo-locating env exported (GIT_DIR is
     * RELATIVE — ".git" — which breaks every git child we spawn after our
     * own chdir-equivalent -C: "fatal: Need a repository"). The helper
     * materializes its own repos; drop the inherited locator state.
     * GIT_PROTOCOL stays: it is the documented v2 handshake forwarding
     * mechanism for connect-capable helpers. */
    unsetenv("GIT_DIR");
    unsetenv("GIT_WORK_TREE");
    unsetenv("GIT_INDEX_FILE");
    unsetenv("GIT_OBJECT_DIRECTORY");
    unsetenv("GIT_ALTERNATE_OBJECT_DIRECTORIES");
    unsetenv("GIT_COMMON_DIR");
    unsetenv("GIT_NAMESPACE");

    if (argv[1] == NULL || argv[2] == NULL)
        die("usage: git-remote-ipfs <remote-name> <url>");
    const char* url = argv[2];

    int is_ipns = 0;
    const char* ref = NULL;
    if (strncmp(url, "ipfs://", 7) == 0)
        ref = url + 7;
    else if (strncmp(url, "ipns://", 7) == 0) {
        is_ipns = 1;
        ref = url + 7;
    } else
        die("unsupported URL scheme (want ipfs:// or ipns://)");
    if (ref[0] == 0)
        die("empty URL path");

    char line[4096];
    if (read_line(STDIN_FILENO, line, sizeof(line)) <= 0)
        return 0;
    if (strcmp(line, "capabilities") != 0)
        die("expected \"capabilities\" handshake");
    write_all(STDOUT_FILENO, "connect\n\n", 9);

    for (;;) {
        ssize_t n = read_line(STDIN_FILENO, line, sizeof(line));
        if (n <= 0)
            return 0;
        if (strncmp(line, "connect ", 8) != 0)
            continue; /* option/state commands we don't implement */
        const char* service = line + 8;
        int want_push = strcmp(service, "git-receive-pack") == 0;
        if (!want_push && strcmp(service, "git-upload-pack") != 0) {
            write_all(STDOUT_FILENO, "error unsupported service\n", 26);
            return 1;
        }
        if (want_push && !is_ipns) {
            /* no connect ack: git treats this as a clean connect failure */
            const char* msg = "error ipfs:// remotes are immutable; push requires ipns://\n";
            write_all(STDOUT_FILENO, msg, strlen(msg));
            return 1;
        }

        /* resolve ipns -> cid */
        char cid[256];
        snprintf(cid, sizeof(cid), "%s", ref);
        if (is_ipns) {
            int tries = DEFAULT_TRIES;
            const char* t = getenv("GIT_IPFS_RESOLVE_TRIES");
            if (t && atoi(t) > 0)
                tries = atoi(t);
            char namebuf[512];
            snprintf(namebuf, sizeof(namebuf), "%s", ref);
            int ok = 0;
            for (int i = 0; i < tries && !ok; i++) {
                char out[512];
                struct sink sk = { out, sizeof(out) };
                char* rargv[] = { (char*)cipfs_bin(), "name", "resolve", namebuf, NULL };
                if (run_capture(rargv, &sk) == 0) {
                    /* kubo shape: {"Path":"/ipfs/<cid>"} (may be bare) */
                    char* s = out;
                    char* p = strstr(s, "/ipfs/");
                    if (p != NULL)
                        s = p + 6;
                    else
                        while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r')
                            s++;
                    char cidbuf[256];
                    size_t ci = 0;
                    while (s[0] && s[0] != '"' && s[0] != '\n' && s[0] != '\r' &&
                           s[0] != ' ' && s[0] != '\t' && s[0] != '}' && ci < sizeof(cidbuf) - 1)
                        cidbuf[ci++] = *s++;
                    cidbuf[ci] = 0;
                    if (ci > 0) {
                        snprintf(cid, sizeof(cid), "%s", cidbuf);
                        ok = 1;
                    }
                }
                if (!ok && i + 1 < tries)
                    sleep(2);
            }
            if (!ok)
                die("could not resolve ipns name (daemon running? name published?)");
        }

        /* materialize the bundle. Cross-node first fetches take ~1-2 min:
         * the want eventually reaches the peer and the block lands in our
         * blockstore (verified BPro<->M1), but the initial want round-trip
         * is far slower than cat's timeout, so retry with backoff. */
        char dir[] = "/tmp/git-remote-ipfs-XXXXXX";
        if (mkdtemp(dir) == NULL)
            die("mkdtemp failed");
        char bundle[600];
        snprintf(bundle, sizeof(bundle), "%s/repo.bundle", dir);
        int have = 0;
        for (int attempt = 0; attempt < 8 && !have; attempt++) {
            if (cat_to_file(cid, bundle) && looks_like_bundle(bundle)) {
                have = 1;
                break;
            }
            /* root may be a unixfs dir: find repo.bundle inside */
            if ((fetch_bundle_from_dir(cid, "repo.bundle", bundle) ||
                 fetch_bundle_from_dir(cid, "bundle", bundle)) &&
                looks_like_bundle(bundle)) {
                have = 1;
                break;
            }
            if (attempt + 1 < 8)
                sleep(15);
        }
        if (!have)
            die("could not fetch a git bundle from that CID (want a bundle file or a dir with repo.bundle)");

        char repodir[600];
        snprintf(repodir, sizeof(repodir), "%s/repo", dir);
        {
            char* cv[] = { "git", "clone", "--bare", bundle, repodir, NULL };
            if (run_simple(cv) != 0)
                die("git clone --bare from bundle failed (corrupt bundle?)");
        }

        /* connect ack: empty line tells git to proceed with the service.
         * Without it git waits forever before sending the first packet. */
        write_all(STDOUT_FILENO, "\n", 1);

        const char* svc = service;
        if (strncmp(svc, "git-", 4) == 0)
            svc += 4; /* "git-upload-pack" -> "git upload-pack" plumbing */
        char* svc_argv[] = { "git", (char*)svc, repodir, NULL };
        int rc = relay_service(svc_argv);
        fprintf(stderr, "git-remote-ipfs: %s exited rc=%d\n", service, rc);

        if (want_push && rc == 0) {
            char newbundle[600];
            snprintf(newbundle, sizeof(newbundle), "%s/new.bundle", dir);
            {
                /* capture git's own stderr so a republish failure is diagnosable */
                char cmd[1500];
                snprintf(cmd, sizeof(cmd), "exec git -C '%s' bundle create '%s' --all 2>&1", repodir, newbundle);
                char* cv[] = { "/bin/sh", "-c", cmd, NULL };
                char out[4096];
                struct sink sk = { out, sizeof(out) };
                if (run_capture(cv, &sk) != 0)
                    die(out[0] ? out : "git bundle create after push failed");
            }
            fprintf(stderr, "git-remote-ipfs: re-bundled, adding to ipfs\n");
            char cmd[1500];
            snprintf(cmd, sizeof(cmd), "exec %s add '%s' 2>/dev/null", cipfs_bin(), newbundle);
            char* av[] = { "/bin/sh", "-c", cmd, NULL };
            char out[4096];
            struct sink sk = { out, sizeof(out) };
            if (run_capture(av, &sk) != 0)
                die("c-ipfs add of new bundle failed (daemon running?)");
            char newcid[256];
            parse_cid_from_add(out, newcid, sizeof(newcid));
            if (newcid[0] == 0)
                die("could not parse CID from c-ipfs add output");
            char* pv[] = { (char*)cipfs_bin(), "name", "publish", newcid, NULL };
            if (run_simple(pv) != 0)
                die("c-ipfs name publish failed");
            fprintf(stderr, "git-remote-ipfs: published %s -> ipns://%s\n", newcid, ref);
        }

        {
            char* rv[] = { "rm", "-rf", dir, NULL };
            run_simple(rv);
        }
        return rc;
    }
}
