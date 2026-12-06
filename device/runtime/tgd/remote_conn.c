#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "crypto.h"
#include "remote.h"

#define MAGIC "TGR1"
#define FRAME_MAX TG_LIMIT_REMOTE_FRAME_MAX

#ifdef TG_HOST
static long test_ms(const char *env, long dflt) {
    const char *v = getenv(env);
    return v ? atol(v) : dflt;
}
#define HANDSHAKE_MS test_ms("TG_TEST_REMOTE_HANDSHAKE_MS", TG_LIMIT_REMOTE_HANDSHAKE_MS)
#define REQUEST_MS test_ms("TG_TEST_REMOTE_REQUEST_MS", TG_LIMIT_REMOTE_REQUEST_MS)
#else
#define HANDSHAKE_MS TG_LIMIT_REMOTE_HANDSHAKE_MS
#define REQUEST_MS TG_LIMIT_REMOTE_REQUEST_MS
#endif

#define REQ_EXEC 0x01
#define REQ_PUT 0x02
#define REQ_GET 0x03
#define REQ_PING 0x04
#define MSG_DATA 0x10
#define MSG_END 0x11
#define RSP_OUT 0x81
#define RSP_EXIT 0x82
#define RSP_OK 0x83
#define RSP_ERR 0x84
#define RSP_FILE 0x85
#define RSP_FILE_END 0x86
#define RSP_STDERR 0x87

#ifdef TG_HOST
#define SHELL_PATH "/bin/sh"
#else
#define SHELL_PATH TG_PATH_SHELL
#endif

volatile sig_atomic_t tgd_remote_stop;

typedef struct {
    int fd;
    uint8_t read_key[32], write_key[32];
    uint64_t read_n, write_n;
} conn;

static uint8_t g_plain[FRAME_MAX];
static uint8_t g_rec[4 + FRAME_MAX + REMOTE_AEAD_TAG_LEN];

static uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void nonce_for(uint64_t n, uint8_t nonce[12]) {
    memset(nonce, 0, 4);
    for (int i = 0; i < 8; i++) nonce[4 + i] = (uint8_t)(n >> (56 - 8 * i));
}

static int wait_fd(int fd, short ev, int64_t deadline) {
    for (;;) {
        if (tgd_remote_stop) return -1;
        int64_t left = deadline - tgc_mono_ms();
        if (left <= 0) return -1;
        struct pollfd p = { fd, ev, 0 };
        int r = poll(&p, 1, left > 500 ? 500 : (int)left);
        if (r > 0) return 0;
        if (r < 0 && errno != EINTR) return -1;
    }
}

static int read_n(int fd, void *buf, size_t n, int64_t deadline) {
    uint8_t *p = buf;
    while (n) {
        if (wait_fd(fd, POLLIN, deadline) < 0) return -1;
        ssize_t r = recv(fd, p, n, 0);
        if (r < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (r <= 0) return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

static int write_n(int fd, const void *buf, size_t n, int64_t deadline) {
    const uint8_t *p = buf;
    while (n) {
        if (wait_fd(fd, POLLOUT, deadline) < 0) return -1;
        ssize_t r = send(fd, p, n, MSG_NOSIGNAL);
        if (r < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (r <= 0) return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

static int send_rec(conn *c, uint8_t type, const void *body, size_t n, int64_t deadline) {
    if (n + 1 > FRAME_MAX) return -1;
    uint8_t nonce[12];
    g_plain[0] = type;
    if (n) memcpy(g_plain + 1, body, n);
    put_be32(g_rec, (uint32_t)(n + 1 + REMOTE_AEAD_TAG_LEN));
    nonce_for(c->write_n++, nonce);
    tgd_aead_seal(c->write_key, nonce, g_rec, 4, g_plain, n + 1, g_rec + 4, g_rec + 4 + n + 1);
    return write_n(c->fd, g_rec, 4 + n + 1 + REMOTE_AEAD_TAG_LEN, deadline);
}

static int recv_rec(conn *c, uint8_t *type, const uint8_t **body, size_t *n, int64_t deadline) {
    uint8_t nonce[12];
    if (read_n(c->fd, g_rec, 4, deadline) < 0) return -1;
    uint32_t len = be32(g_rec);
    if (len < 1 + REMOTE_AEAD_TAG_LEN || len > FRAME_MAX + REMOTE_AEAD_TAG_LEN) return -1;
    if (read_n(c->fd, g_rec + 4, len, deadline) < 0) return -1;
    size_t plen = len - REMOTE_AEAD_TAG_LEN;
    nonce_for(c->read_n++, nonce);
    if (tgd_aead_open(c->read_key, nonce, g_rec, 4, g_rec + 4, plen, g_rec + 4 + plen, g_plain) < 0) return -1;
    *type = g_plain[0];
    *body = g_plain + 1;
    *n = plen - 1;
    return 0;
}

static int send_err(conn *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static int send_err(conn *c, const char *fmt, ...) {
    char msg[300];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    return send_rec(c, RSP_ERR, msg, strlen(msg), tgc_mono_ms() + 2000);
}

static void kdf(const remote_key *k, const char *label, const uint8_t *nc, const uint8_t *ns, uint8_t out[32]) {
    uint8_t m[32 + REMOTE_KID_LEN + 2 * REMOTE_NONCE_LEN];
    size_t ll = strlen(label);
    memcpy(m, label, ll);
    memcpy(m + ll, k->kid, REMOTE_KID_LEN);
    memcpy(m + ll + REMOTE_KID_LEN, nc, REMOTE_NONCE_LEN);
    memcpy(m + ll + REMOTE_KID_LEN + REMOTE_NONCE_LEN, ns, REMOTE_NONCE_LEN);
    tgd_hmac_sha256(k->key, REMOTE_KEY_LEN, m, ll + REMOTE_KID_LEN + 2 * REMOTE_NONCE_LEN, out);
}

static int handshake(conn *c, const char *peer) {
    int64_t deadline = tgc_mono_ms() + HANDSHAKE_MS;
    uint8_t hello[4 + REMOTE_KID_LEN + REMOTE_NONCE_LEN], ns[REMOTE_NONCE_LEN], reply[REMOTE_NONCE_LEN + REMOTE_MAC_LEN];
    uint8_t want[REMOTE_MAC_LEN], got[REMOTE_MAC_LEN];
    remote_key k;
    if (read_n(c->fd, hello, sizeof hello, deadline) < 0) { tgc_log('W', "remote", "%s: no hello", peer); return -1; }
    if (memcmp(hello, MAGIC, 4)) { tgc_log('W', "remote", "%s: not a tgr1 client", peer); return -1; }
    const uint8_t *nc = hello + 4 + REMOTE_KID_LEN;
    if (remote_keys_find(hello + 4, &k) < 0) { tgc_log('W', "remote", "%s: unknown key id", peer); return -1; }
    if (tgd_random(ns, sizeof ns) < 0) return -1;
    memcpy(reply, ns, sizeof ns);
    kdf(&k, "tgr1-server", nc, ns, reply + sizeof ns);
    if (write_n(c->fd, reply, sizeof reply, deadline) < 0) return -1;
    if (read_n(c->fd, got, sizeof got, deadline) < 0) { tgc_log('W', "remote", "%s: no proof", peer); return -1; }
    kdf(&k, "tgr1-client", nc, ns, want);
    if (!tgd_ct_equal(want, got, sizeof want)) { tgc_log('W', "remote", "%s: wrong key for %s", peer, k.label); return -1; }
    kdf(&k, "tgr1-c2s", nc, ns, c->read_key);
    kdf(&k, "tgr1-s2c", nc, ns, c->write_key);
    tgc_log('I', "remote", "%s: %s authenticated", peer, k.label);
    memset(&k, 0, sizeof k);
    return 0;
}

static int path_ok(const char *p, size_t len, char *why, size_t whyn) {
    if (len == 0 || len >= TGC_PATH_MAX - 40 || p[0] != '/' || memchr(p, 0, len)) { snprintf(why, whyn, "bad path"); return 0; }
    for (const char *s = p; *s; s++)
        if (*s == '/' && s[1] == '.' && s[2] == '.' && (s[3] == '/' || !s[3])) { snprintf(why, whyn, "path has .."); return 0; }
    static const char *const denied[] = { "/system", "/vendor" };
    for (size_t i = 0; i < sizeof denied / sizeof denied[0]; i++) {
        size_t n = strlen(denied[i]);
        if (!strncmp(p, denied[i], n) && (p[n] == '/' || !p[n])) { snprintf(why, whyn, "%s is never written from here", denied[i]); return 0; }
    }
    return 1;
}

static void kill_group(pid_t pid) {
    kill(-pid, SIGKILL);
    kill(pid, SIGKILL);
}

static int do_exec(conn *c, const uint8_t *body, size_t n) {
    if (n < 5) return send_err(c, "short exec request");
    uint32_t tmo = be32(body);
    char *cmd = malloc(n - 4 + 1);
    if (!cmd) return send_err(c, "out of memory");
    memcpy(cmd, body + 4, n - 4);
    cmd[n - 4] = 0;
    if (strlen(cmd) != n - 4) { free(cmd); return send_err(c, "NUL in command"); }
    if (tmo == 0 || tmo > TG_LIMIT_REMOTE_EXEC_MAX_MS) tmo = TG_LIMIT_REMOTE_EXEC_MAX_MS;

    int po[2], pe[2];
    if (pipe2(po, O_CLOEXEC) < 0) { free(cmd); return send_err(c, "pipe: %s", strerror(errno)); }
    if (pipe2(pe, O_CLOEXEC) < 0) { close(po[0]); close(po[1]); free(cmd); return send_err(c, "pipe: %s", strerror(errno)); }
    pid_t pid = fork();
    if (pid < 0) {
        close(po[0]); close(po[1]); close(pe[0]); close(pe[1]);
        free(cmd);
        return send_err(c, "fork: %s", strerror(errno));
    }
    if (pid == 0) {
        setsid();
        signal(SIGPIPE, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        int nul = open("/dev/null", O_RDONLY);
        if (nul >= 0) { dup2(nul, 0); if (nul > 2) close(nul); }
        dup2(po[1], 1);
        dup2(pe[1], 2);
        for (int fd = 3; fd < 1024; fd++) close(fd);
        unsetenv("LD_PRELOAD");
        execl(SHELL_PATH, "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    free(cmd);
    close(po[1]);
    close(pe[1]);
    int fds[2] = { po[0], pe[0] };
    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    fcntl(fds[1], F_SETFL, O_NONBLOCK);

    int64_t deadline = tgc_mono_ms() + tmo, last_send = tgc_mono_ms();
    int exited = 0, status = 0, timed_out = 0, aborted = 0;
    uint8_t buf[REMOTE_CHUNK];
    for (;;) {
        int was_exited = exited, progressed = 0;
        struct pollfd p[3] = { { fds[0], POLLIN, 0 }, { fds[1], POLLIN, 0 }, { c->fd, POLLIN, 0 } };
        int r = poll(p, 3, exited ? 0 : 100);
        if (r < 0 && errno != EINTR) break;
        if (tgd_remote_stop) {
            for (int i = 0; i < 2; i++) if (fds[i] >= 0) close(fds[i]);
            return -1;
        }
        if (r > 0 && p[2].revents) { aborted = 1; break; }
        for (int i = 0; i < 2 && !aborted; i++) {
            if (r <= 0 || !(p[i].revents & (POLLIN | POLLHUP))) continue;
            ssize_t got = read(fds[i], buf, sizeof buf);
            if (got > 0) {
                progressed = 1;
                last_send = tgc_mono_ms();
                if (send_rec(c, i ? RSP_STDERR : RSP_OUT, buf, (size_t)got, last_send + 30000) < 0) aborted = 1;
            } else if (got == 0) {
                close(fds[i]);
                fds[i] = -1;
            }
        }
        if (aborted) break;
        if (!exited && waitpid(pid, &status, WNOHANG) == pid) exited = 1;
        if (was_exited && !progressed) break;
        int64_t now = tgc_mono_ms();
        if (!exited && now >= deadline) { timed_out = 1; break; }
        if (!exited && now - last_send >= 5000) {
            if (send_rec(c, RSP_OUT, NULL, 0, now + 30000) < 0) { aborted = 1; break; }
            last_send = now;
        }
    }
    for (int i = 0; i < 2; i++) if (fds[i] >= 0) close(fds[i]);
    if (aborted || timed_out) {
        if (!exited) kill_group(pid);
        if (!exited) waitpid(pid, &status, 0);
    }
    if (aborted) return -1;
    int code = timed_out ? 124 : WIFEXITED(status) ? WEXITSTATUS(status) : WIFSIGNALED(status) ? 128 + WTERMSIG(status) : -1;
    if (timed_out) {
        char note[80];
        int l = snprintf(note, sizeof note, "tgd remote: timed out after %u ms\n", tmo);
        send_rec(c, RSP_STDERR, note, (size_t)l, tgc_mono_ms() + 2000);
    }
    uint8_t ex[4];
    put_be32(ex, (uint32_t)code);
    return send_rec(c, RSP_EXIT, ex, 4, tgc_mono_ms() + 5000);
}

static int do_put(conn *c, const uint8_t *body, size_t n) {
    if (n < 6) return send_err(c, "short put request");
    uint32_t mode = be32(body) & 0777;
    size_t plen = (size_t)body[4] << 8 | body[5];
    char path[TGC_PATH_MAX], why[96], real[TGC_PATH_MAX], tmp[TGC_PATH_MAX + 32];
    if (n != 6 + plen || plen >= sizeof path) return send_err(c, "bad put request");
    memcpy(path, body + 6, plen);
    path[plen] = 0;
    if (!path_ok(path, plen, why, sizeof why)) return send_err(c, "%s", why);
    tgc_path(real, sizeof real, path);
    snprintf(tmp, sizeof tmp, "%s.tgr.%d", real, (int)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return send_err(c, "cannot create %s: %s", path, strerror(errno));
    if (send_rec(c, RSP_OK, NULL, 0, tgc_mono_ms() + 5000) < 0) { close(fd); unlink(tmp); return -1; }
    int bad = 0;
    char bad_msg[120] = "";
    for (;;) {
        uint8_t type;
        const uint8_t *data;
        size_t dn;
        if (recv_rec(c, &type, &data, &dn, tgc_mono_ms() + REQUEST_MS) < 0) { close(fd); unlink(tmp); return -1; }
        if (type == MSG_END) break;
        if (type != MSG_DATA) { close(fd); unlink(tmp); return send_err(c, "unexpected message 0x%02x in an upload", type); }
        while (!bad && dn) {
            ssize_t w = write(fd, data, dn);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) { bad = 1; snprintf(bad_msg, sizeof bad_msg, "write %s: %s", path, strerror(errno)); break; }
            data += w;
            dn -= (size_t)w;
        }
    }
    if (!bad && fchmod(fd, (mode_t)mode) < 0) { bad = 1; snprintf(bad_msg, sizeof bad_msg, "chmod %s: %s", path, strerror(errno)); }
    if (close(fd) < 0 && !bad) { bad = 1; snprintf(bad_msg, sizeof bad_msg, "close %s: %s", path, strerror(errno)); }
    if (!bad && rename(tmp, real) < 0) { bad = 1; snprintf(bad_msg, sizeof bad_msg, "rename to %s: %s", path, strerror(errno)); }
    if (bad) { unlink(tmp); return send_err(c, "%s", bad_msg); }
    tgc_log('I', "remote", "put %s", path);
    return send_rec(c, RSP_OK, NULL, 0, tgc_mono_ms() + 5000);
}

static int do_get(conn *c, const uint8_t *body, size_t n) {
    char path[TGC_PATH_MAX], real[TGC_PATH_MAX];
    if (n == 0 || n >= sizeof path) return send_err(c, "bad get request");
    memcpy(path, body, n);
    path[n] = 0;
    if (strlen(path) != n || path[0] != '/') return send_err(c, "bad path");
    tgc_path(real, sizeof real, path);
    int fd = open(real, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return send_err(c, "cannot open %s: %s", path, strerror(errno));
    struct stat st;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) { close(fd); return send_err(c, "%s is not a regular file", path); }
    uint8_t buf[REMOTE_CHUNK];
    uint64_t total = 0;
    for (;;) {
        ssize_t r = read(fd, buf, sizeof buf);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) { int e = errno; close(fd); return send_err(c, "read %s: %s", path, strerror(e)); }
        if (r == 0) break;
        if (send_rec(c, RSP_FILE, buf, (size_t)r, tgc_mono_ms() + 30000) < 0) { close(fd); return -1; }
        total += (uint64_t)r;
    }
    close(fd);
    uint8_t end[8];
    for (int i = 0; i < 8; i++) end[i] = (uint8_t)(total >> (56 - 8 * i));
    return send_rec(c, RSP_FILE_END, end, 8, tgc_mono_ms() + 5000);
}

void remote_serve_conn(int fd) {
    conn c;
    memset(&c, 0, sizeof c);
    c.fd = fd;
    struct sockaddr_in sa;
    socklen_t sl = sizeof sa;
    char peer[INET_ADDRSTRLEN] = "?";
    if (getpeername(fd, (struct sockaddr *)&sa, &sl) == 0) inet_ntop(AF_INET, &sa.sin_addr, peer, sizeof peer);
    if (handshake(&c, peer) < 0) return;
    uint8_t type;
    const uint8_t *body;
    size_t n;
    if (recv_rec(&c, &type, &body, &n, tgc_mono_ms() + REQUEST_MS) < 0) return;
    int rc = 0;
    switch (type) {
    case REQ_EXEC: rc = do_exec(&c, body, n); break;
    case REQ_PUT: rc = do_put(&c, body, n); break;
    case REQ_GET: rc = do_get(&c, body, n); break;
    case REQ_PING: rc = send_rec(&c, RSP_OK, NULL, 0, tgc_mono_ms() + 2000); break;
    default: rc = send_err(&c, "unknown request 0x%02x", type); break;
    }
    if (rc < 0) tgc_log('W', "remote", "%s: request 0x%02x ended early", peer, type);
}
