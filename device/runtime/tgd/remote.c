#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "crypto.h"
#include "remote.h"
#include "tgd.h"

static void keys_path(char *p, size_t n) { tgc_join(p, n, TG_PATH_STATE, TG_FILE_REMOTE_KEYS); }
static void lock_path(char *p, size_t n) { tgc_join(p, n, TG_PATH_RUN, TG_FILE_REMOTE_LOCK); }

void remote_hex(const uint8_t *p, size_t n, char *out) {
    static const char d[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = d[p[i] >> 4];
        out[2 * i + 1] = d[p[i] & 15];
    }
    out[2 * n] = 0;
}

static int nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

int remote_unhex(const char *s, uint8_t *out, size_t n) {
    for (size_t i = 0; i < n; i++) {
        int a = nibble(s[2 * i]), b = a < 0 ? -1 : nibble(s[2 * i + 1]);
        if (b < 0) return -1;
        out[i] = (uint8_t)(a << 4 | b);
    }
    return s[2 * n] == 0 || s[2 * n] == ' ' ? 0 : -1;
}

int remote_keys_load(remote_key *out, int max) {
    char p[TGC_PATH_MAX], buf[8192];
    keys_path(p, sizeof p);
    if (tgc_read(p, buf, sizeof buf) < 0) return 0;
    int n = 0;
    for (char *line = strtok(buf, "\n"); line && n < max; line = strtok(NULL, "\n")) {
        char kid[2 * REMOTE_KID_LEN + 1], key[2 * REMOTE_KEY_LEN + 1], label[REMOTE_LABEL_LEN];
        long created;
        if (sscanf(line, "%16s %64s %ld %47s", kid, key, &created, label) != 4) continue;
        remote_key *k = &out[n];
        if (strlen(kid) != 2 * REMOTE_KID_LEN || strlen(key) != 2 * REMOTE_KEY_LEN) continue;
        if (remote_unhex(kid, k->kid, REMOTE_KID_LEN) < 0 || remote_unhex(key, k->key, REMOTE_KEY_LEN) < 0) continue;
        k->created = created;
        snprintf(k->label, sizeof k->label, "%s", label);
        n++;
    }
    memset(buf, 0, sizeof buf);
    return n;
}

int remote_keys_find(const uint8_t kid[REMOTE_KID_LEN], remote_key *out) {
    remote_key all[TG_LIMIT_REMOTE_KEYS_MAX];
    int n = remote_keys_load(all, TG_LIMIT_REMOTE_KEYS_MAX), found = -1;
    for (int i = 0; i < n; i++)
        if (found < 0 && tgd_ct_equal(all[i].kid, kid, REMOTE_KID_LEN)) { *out = all[i]; found = 0; }
    memset(all, 0, sizeof all);
    return found;
}

static int keys_save(const remote_key *k, int n) {
    char p[TGC_PATH_MAX], buf[8192];
    size_t len = 0;
    for (int i = 0; i < n; i++) {
        char kid[2 * REMOTE_KID_LEN + 1], key[2 * REMOTE_KEY_LEN + 1];
        remote_hex(k[i].kid, REMOTE_KID_LEN, kid);
        remote_hex(k[i].key, REMOTE_KEY_LEN, key);
        len += (size_t)snprintf(buf + len, sizeof buf - len, "%s %s %ld %s\n", kid, key, k[i].created, k[i].label);
    }
    keys_path(p, sizeof p);
    int rc = tgc_write_atomic(p, buf, len, 0600);
    memset(buf, 0, sizeof buf);
    return rc;
}

int remote_peer_ok(uint32_t peer, const remote_if *ifs, int n) {
    if ((peer >> 24) == 127) return 1;
    int local = (peer >> 24) == 10 || (peer >> 20) == 0xAC1 || (peer >> 16) == 0xC0A8 || (peer >> 16) == 0xA9FE;
    if (!local) return 0;
    for (int i = 0; i < n; i++)
        if (ifs[i].mask && (peer & ifs[i].mask) == (ifs[i].addr & ifs[i].mask)) return 1;
    return 0;
}

static int interfaces(remote_if *out, int max) {
    struct ifaddrs *all, *a;
    int n = 0;
    if (getifaddrs(&all) < 0) return 0;
    for (a = all; a && n < max; a = a->ifa_next) {
        if (!a->ifa_addr || !a->ifa_netmask || a->ifa_addr->sa_family != AF_INET) continue;
        if (!(a->ifa_flags & IFF_UP) || (a->ifa_flags & IFF_LOOPBACK)) continue;
        out[n].addr = ntohl(((struct sockaddr_in *)a->ifa_addr)->sin_addr.s_addr);
        out[n].mask = ntohl(((struct sockaddr_in *)a->ifa_netmask)->sin_addr.s_addr);
        n++;
    }
    freeifaddrs(all);
    return n;
}

static int lock_probe(long *pid) {
    char p[TGC_PATH_MAX], buf[32];
    lock_path(p, sizeof p);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    int held = flock(fd, LOCK_SH | LOCK_NB) < 0 && errno == EWOULDBLOCK;
    if (!held) flock(fd, LOCK_UN);
    long got = 0;
    ssize_t r = read(fd, buf, sizeof buf - 1);
    if (r > 0) { buf[r] = 0; got = atol(buf); }
    close(fd);
    if (pid) *pid = held ? got : 0;
    return held;
}

int remote_stop_running(void) {
    long pid = 0;
    if (!lock_probe(&pid)) return 0;
    if (pid > 1) kill((pid_t)pid, SIGTERM);
    for (int t = 0; t < TG_LIMIT_REMOTE_STOP_MS; t += 100) {
        if (!lock_probe(NULL)) return 1;
        tgc_sleep_ms(100);
    }
    if (pid > 1) kill((pid_t)pid, SIGKILL);
    tgc_sleep_ms(200);
    return lock_probe(NULL) ? -1 : 1;
}

static volatile sig_atomic_t g_term;
static int g_lock = -1;

static void on_term(int sig) {
    (void)sig;
    g_term = 1;
    tgd_remote_stop = 1;
}

typedef struct {
    pid_t pid[TG_LIMIT_REMOTE_CONN_MAX];
} handlers;

static int handlers_reap(handlers *h) {
    int live = 0;
    for (int i = 0; i < TG_LIMIT_REMOTE_CONN_MAX; i++) {
        if (h->pid[i] <= 0) continue;
        if (waitpid(h->pid[i], NULL, WNOHANG) == h->pid[i]) h->pid[i] = 0;
        else live++;
    }
    return live;
}

static void handlers_stop(handlers *h) {
    for (int i = 0; i < TG_LIMIT_REMOTE_CONN_MAX; i++)
        if (h->pid[i] > 0) kill(h->pid[i], SIGTERM);
    for (int t = 0; t < 1000 && handlers_reap(h); t += 50) tgc_sleep_ms(50);
    for (int i = 0; i < TG_LIMIT_REMOTE_CONN_MAX; i++)
        if (h->pid[i] > 0) { kill(h->pid[i], SIGKILL); waitpid(h->pid[i], NULL, 0); }
}

static void accept_one(int lfd, handlers *h) {
    struct sockaddr_in sa;
    socklen_t sl = sizeof sa;
    int fd = accept(lfd, (struct sockaddr *)&sa, &sl);
    if (fd >= 0) fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (fd < 0) return;
    char peer[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &sa.sin_addr, peer, sizeof peer);
    remote_if ifs[16];
    int n = interfaces(ifs, 16);
    if (!remote_peer_ok(ntohl(sa.sin_addr.s_addr), ifs, n)) {
        tgc_log('W', "remote", "refused %s: not on a local network of the goggles", peer);
        close(fd);
        return;
    }
    int slot = -1;
    for (int i = 0; i < TG_LIMIT_REMOTE_CONN_MAX && slot < 0; i++)
        if (h->pid[i] <= 0) slot = i;
    if (slot < 0) {
        tgc_log('W', "remote", "refused %s: %d connections already", peer, TG_LIMIT_REMOTE_CONN_MAX);
        close(fd);
        return;
    }
    pid_t pid = fork();
    if (pid < 0) { close(fd); return; }
    if (pid == 0) {
        close(lfd);
        if (g_lock >= 0) close(g_lock);
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() == 1) _exit(0);
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        remote_serve_conn(fd);
        close(fd);
        _exit(0);
    }
    h->pid[slot] = pid;
    close(fd);
}

static int cmd_serve(int argc, char **argv) {
    int detach = 0, port = TG_LIMIT_REMOTE_PORT;
    const char *bind_addr = "0.0.0.0";
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "--detach")) detach = 1;
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--bind") && i + 1 < argc) bind_addr = argv[++i];
        else return tgd_fail("usage: tgd remote serve [--detach] [--port N] [--bind ADDR]");
    }
#ifdef TG_HOST
    int port_min = 0;
#else
    int port_min = 1;
#endif
    if (port < port_min || port > 65535) return tgd_fail("bad port %d", port);
    struct in_addr ba;
    if (inet_pton(AF_INET, bind_addr, &ba) != 1) return tgd_fail("bad address %s", bind_addr);

    char err[200];
    if (tgd_tree_ensure(NULL, err, sizeof err) < 0) return tgd_fail("%s", err);
    remote_key keys[TG_LIMIT_REMOTE_KEYS_MAX];
    int paired = remote_keys_load(keys, TG_LIMIT_REMOTE_KEYS_MAX);
    memset(keys, 0, sizeof keys);
    if (!paired) return tgd_fail("no host is paired: pair one over USB first (tg remote pair)");

    char lp[TGC_PATH_MAX];
    lock_path(lp, sizeof lp);
    int lock = open(lp, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    g_lock = lock;
    if (lock < 0) return tgd_fail("cannot open %s: %s", lp, strerror(errno));
    if (flock(lock, LOCK_EX | LOCK_NB) < 0) {
        long pid = 0;
        lock_probe(&pid);
        return tgd_fail("already running (pid %ld)", pid);
    }

    int lfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (lfd < 0) return tgd_fail("socket: %s", strerror(errno));
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr = ba;
    sa.sin_port = htons((uint16_t)port);
    if (bind(lfd, (struct sockaddr *)&sa, sizeof sa) < 0 || listen(lfd, 8) < 0) return tgd_fail("cannot listen on %s:%d: %s", bind_addr, port, strerror(errno));
    socklen_t sl = sizeof sa;
    getsockname(lfd, (struct sockaddr *)&sa, &sl);
    port = ntohs(sa.sin_port);

    char self[128];
    if (tgc_self_version(self, sizeof self) == 0) tgc_version_hold(self, 0);

    pid_t child = detach ? fork() : getpid();
    if (child < 0) return tgd_fail("fork: %s", strerror(errno));
    if (detach && child > 0) {
        printf("{\"ok\":true,\"pid\":%d,\"port\":%d}\n", (int)child, port);
        fflush(stdout);
        _exit(0);
    }
    if (detach) {
        setsid();
        int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); if (nul > 2) close(nul); }
    } else {
        printf("{\"ok\":true,\"pid\":%d,\"port\":%d}\n", (int)getpid(), port);
        fflush(stdout);
    }
    if (ftruncate(lock, 0) == 0) dprintf(lock, "%d\n", (int)getpid());

    struct sigaction sg;
    memset(&sg, 0, sizeof sg);
    sg.sa_handler = on_term;
    sigaction(SIGTERM, &sg, NULL);
    sigaction(SIGINT, &sg, NULL);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_DFL);
    unsetenv("LD_PRELOAD");
    tgc_log('I', "remote", "listening on %s:%d (pid %d, %d paired)", bind_addr, port, (int)getpid(), paired);

    handlers h;
    memset(&h, 0, sizeof h);
    while (!g_term) {
        struct pollfd p = { lfd, POLLIN, 0 };
        int r = poll(&p, 1, 500);
        handlers_reap(&h);
        if (r > 0 && (p.revents & POLLIN)) accept_one(lfd, &h);
    }
    handlers_stop(&h);
    tgc_log('I', "remote", "stopped");
    return 0;
}

static int cmd_pair(int argc, char **argv) {
    const char *label = argc >= 4 ? argv[3] : "host";
    if (!tgc_valid_token(label, REMOTE_LABEL_LEN - 1) || !*label) return tgd_fail("bad label (letters, digits, . _ + - only, up to %d)", REMOTE_LABEL_LEN - 1);
    char err[200];
    if (tgd_tree_ensure(NULL, err, sizeof err) < 0) return tgd_fail("%s", err);
    remote_key keys[TG_LIMIT_REMOTE_KEYS_MAX];
    int n = remote_keys_load(keys, TG_LIMIT_REMOTE_KEYS_MAX);
    if (n >= TG_LIMIT_REMOTE_KEYS_MAX) return tgd_fail("%d hosts are paired already: revoke one first", n);
    remote_key *k = &keys[n];
    memset(k, 0, sizeof *k);
    if (tgd_random(k->kid, sizeof k->kid) < 0 || tgd_random(k->key, sizeof k->key) < 0) return tgd_fail("no random numbers: %s", strerror(errno));
    k->created = (long)(tgc_now_ms() / 1000);
    snprintf(k->label, sizeof k->label, "%s", label);
    if (keys_save(keys, n + 1) < 0) return tgd_fail("cannot write the key file: %s", strerror(errno));
    char kid[2 * REMOTE_KID_LEN + 1], key[2 * REMOTE_KEY_LEN + 1];
    remote_hex(k->kid, REMOTE_KID_LEN, kid);
    remote_hex(k->key, REMOTE_KEY_LEN, key);
    tgc_log('I', "remote", "paired %s (%s)", label, kid);
    printf("{\"ok\":true,\"kid\":\"%s\",\"key\":\"%s\",\"label\":\"%s\",\"port\":%d}\n", kid, key, label, TG_LIMIT_REMOTE_PORT);
    memset(keys, 0, sizeof keys);
    return 0;
}

static int cmd_revoke(int argc, char **argv) {
    if (argc < 4) return tgd_fail("usage: tgd remote revoke <kid|all>");
    remote_key keys[TG_LIMIT_REMOTE_KEYS_MAX];
    int n = remote_keys_load(keys, TG_LIMIT_REMOTE_KEYS_MAX), kept = 0, all = !strcmp(argv[3], "all");
    for (int i = 0; i < n; i++) {
        char kid[2 * REMOTE_KID_LEN + 1];
        remote_hex(keys[i].kid, REMOTE_KID_LEN, kid);
        if (all || !strcmp(kid, argv[3])) continue;
        keys[kept++] = keys[i];
    }
    if (kept == n) { memset(keys, 0, sizeof keys); return tgd_fail("no such key: %s", argv[3]); }
    if (keys_save(keys, kept) < 0) return tgd_fail("cannot write the key file: %s", strerror(errno));
    tgc_log('I', "remote", "revoked %d key%s", n - kept, n - kept == 1 ? "" : "s");
    memset(keys, 0, sizeof keys);
    printf("{\"ok\":true,\"removed\":%d,\"left\":%d}\n", n - kept, kept);
    return 0;
}

static void print_adb_tcp(void) {
    char v[32];
    long port = plat_prop_get("service.adb.tcp.port", v, sizeof v) > 0 ? atol(v) : 0;
    if (port <= 0) { fputs(",\"adb_tcp\":{\"port\":0,\"listening\":false}", stdout); return; }
    char p[TGC_PATH_MAX], buf[16384];
    tgc_path(p, sizeof p, "/proc/net/tcp");
    if (tgc_read(p, buf, sizeof buf) < 0) { printf(",\"adb_tcp\":{\"port\":%ld,\"listening\":null}", port); return; }
    int listening = 0, any = 0;
    for (char *line = strtok(buf, "\n"); line; line = strtok(NULL, "\n")) {
        unsigned addr, lport, st;
        if (sscanf(line, " %*d: %x:%x %*x:%*x %x", &addr, &lport, &st) != 3) continue;
        if (st == 0x0A && (long)lport == port) { listening = 1; any |= addr == 0; }
    }
    printf(",\"adb_tcp\":{\"port\":%ld,\"listening\":%s,\"all_interfaces\":%s}", port, listening ? "true" : "false", any ? "true" : "false");
}

static int cmd_status(void) {
    long pid = 0;
    int running = lock_probe(&pid);
    remote_key keys[TG_LIMIT_REMOTE_KEYS_MAX];
    int n = remote_keys_load(keys, TG_LIMIT_REMOTE_KEYS_MAX);
    printf("{\"ok\":true,\"running\":%s,\"pid\":%ld,\"port\":%d,\"hosts\":[", running ? "true" : "false", running ? pid : 0, TG_LIMIT_REMOTE_PORT);
    for (int i = 0; i < n; i++) {
        char kid[2 * REMOTE_KID_LEN + 1];
        remote_hex(keys[i].kid, REMOTE_KID_LEN, kid);
        printf("%s{\"kid\":\"%s\",\"label\":", i ? "," : "", kid);
        tgc_json_str(stdout, keys[i].label);
        printf(",\"created\":%ld}", keys[i].created);
    }
    fputs("]", stdout);
    print_adb_tcp();
    fputs("}\n", stdout);
    memset(keys, 0, sizeof keys);
    return 0;
}

static int cmd_off(void) {
    int r = remote_stop_running();
    if (r < 0) return tgd_fail("the listener did not stop");
    printf("{\"ok\":true,\"was_running\":%s}\n", r ? "true" : "false");
    return 0;
}

#ifdef TG_HOST
static int cmd_peer_ok(int argc, char **argv) {
    remote_if ifs[16];
    int n = 0;
    struct in_addr a;
    if (argc < 4 || inet_pton(AF_INET, argv[3], &a) != 1) return tgd_fail("usage: tgd remote peer-ok <peer> [addr/prefix ...]");
    uint32_t peer = ntohl(a.s_addr);
    for (int i = 4; i < argc && n < 16; i++) {
        char ip[32];
        int bits;
        if (sscanf(argv[i], "%31[0-9.]/%d", ip, &bits) != 2 || inet_pton(AF_INET, ip, &a) != 1 || bits < 0 || bits > 32) return tgd_fail("bad interface %s", argv[i]);
        ifs[n].addr = ntohl(a.s_addr);
        ifs[n].mask = bits ? 0xFFFFFFFFu << (32 - bits) : 0;
        n++;
    }
    printf("{\"ok\":true,\"allowed\":%s}\n", remote_peer_ok(peer, ifs, n) ? "true" : "false");
    return 0;
}
#endif

int cmd_remote(int argc, char **argv) {
    const char *sub = argc >= 3 ? argv[2] : "status";
    if (!strcmp(sub, "status")) return cmd_status();
    if (!strcmp(sub, "serve")) return cmd_serve(argc, argv);
    if (!strcmp(sub, "off")) return cmd_off();
    if (!strcmp(sub, "pair")) return cmd_pair(argc, argv);
    if (!strcmp(sub, "revoke")) return cmd_revoke(argc, argv);
#ifdef TG_HOST
    if (!strcmp(sub, "peer-ok")) return cmd_peer_ok(argc, argv);
#endif
    return tgd_fail("usage: tgd remote status|serve [--detach] [--port N] [--bind ADDR]|off|pair [label]|revoke <kid|all>");
}
