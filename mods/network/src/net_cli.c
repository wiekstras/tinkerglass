// SPDX-License-Identifier: AGPL-3.0-or-later
/* `up` brings a link up, then leaves a process of the same name behind (the holder, its pid in the state
 * file) that takes it down on SIGTERM (`down`, or tgd stopping the session) or when the link's daemon dies.
 * State file format and exit codes: README. */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "net_internal.h"
#include "tg_contract.h"
#include "tg_status.h"

enum { EXIT_FAIL = 1, EXIT_USAGE = 2, EXIT_OFF = 3 };
enum { ST_NONE, ST_STARTING, ST_UP, ST_STOPPING };

typedef struct {
    int kind;
    char link[16];
    char mode[8];
    long pid;
    unsigned long long start;   /* the holder's start time: a pid alone can be reused */
    char ifname[IFNAMSIZ];
    char address[INET_ADDRSTRLEN];
    char ssid[64];
    long since;
    char band[8];               /* the Wi-Fi band setting the link came up with */
} state_t;

static volatile sig_atomic_t g_stop;
static FILE *g_log;
static char g_said[512];

static void status_publish(void);

static void on_term(int sig) { (void)sig; g_stop = 1; }

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...) {
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    snprintf(g_said, sizeof g_said, "%s", b);
    fprintf(stderr, "network: %s\n", b);
    if (g_log) {
        fprintf(g_log, "%lld %s\n", (long long)time(NULL), b);
        fflush(g_log);
    }
}

/* why the last `up` failed or its link went away, for the Network page; removed once a link comes up */
static void failure_store(int failed) {
    char p[NET_PATH_MAX];
    sys_run_path(p, sizeof p, NET_FAILURE_FILE);
    if (!failed || !*g_said) {
        unlink(p);
    } else {
        FILE *f = fopen(p, "we");
        if (f) {
            fprintf(f, "%s\n", g_said);
            fclose(f);
        }
    }
    status_publish();
}

static void log_open(void) {
    char p[NET_PATH_MAX], old[NET_PATH_MAX + 4];
    sys_run_path(p, sizeof p, TG_NETWORK_LOG_FILE);
    snprintf(old, sizeof old, "%s.1", p);
    rename(p, old);
    g_log = fopen(p, "we");
}

static void state_path(char *out, size_t n) { sys_run_path(out, n, TG_NETWORK_STATE_FILE); }

static int same_holder(const state_t *a, const state_t *b) { return a->pid == b->pid && a->start == b->start; }

/* the process the state file names, not a later one that got its pid, nor its zombie (proc_start) */
static int proc_is_holder(const state_t *s) {
    char p[64], b[32];
    snprintf(p, sizeof p, "/proc/%ld/comm", s->pid);
    int n = sys_read(p, b, sizeof b);
    if (n <= 0 || !s->start) return 0;
    b[strcspn(b, "\r\n")] = 0;
    return !strcmp(b, TG_NETWORK_MOD) && proc_start("/proc", (pid_t)s->pid) == s->start && kill((pid_t)s->pid, 0) == 0;
}

static int state_read(state_t *s) {
    char p[NET_PATH_MAX], text[1024];
    memset(s, 0, sizeof *s);
    state_path(p, sizeof p);
    if (sys_read(p, text, sizeof text) < 0) return ST_NONE;
    for (char *l = strtok(text, "\n"); l; l = strtok(NULL, "\n")) {
        char *eq = strchr(l, '=');
        if (!eq) continue;
        *eq++ = 0;
        if (!strcmp(l, "state"))
            s->kind = !strcmp(eq, "up") ? ST_UP : !strcmp(eq, "starting") ? ST_STARTING : !strcmp(eq, "stopping") ? ST_STOPPING : ST_NONE;
        else if (!strcmp(l, "link")) snprintf(s->link, sizeof s->link, "%s", eq);
        else if (!strcmp(l, "mode")) snprintf(s->mode, sizeof s->mode, "%s", eq);
        else if (!strcmp(l, "pid")) s->pid = strtol(eq, NULL, 10);
        else if (!strcmp(l, "start")) s->start = strtoull(eq, NULL, 10);
        else if (!strcmp(l, "interface")) snprintf(s->ifname, sizeof s->ifname, "%s", eq);
        else if (!strcmp(l, "address")) snprintf(s->address, sizeof s->address, "%s", eq);
        else if (!strcmp(l, "ssid")) snprintf(s->ssid, sizeof s->ssid, "%s", eq);
        else if (!strcmp(l, "since")) s->since = strtol(eq, NULL, 10);
        else if (!strcmp(l, "band")) snprintf(s->band, sizeof s->band, "%s", eq);
    }
    return s->kind;
}

/* a state whose holder is gone is no state; s keeps what the file said */
static int state_live(state_t *s) {
    int k = state_read(s);
    if (k == ST_NONE || !proc_is_holder(s)) return ST_NONE;
    return k;
}

/* the state file still names me (pid and start time), in any state */
static int state_names(const state_t *me, state_t *cur) { return state_read(cur) != ST_NONE && same_holder(cur, me); }

static const char *kind_name(int k) {
    return k == ST_UP ? "up" : k == ST_STARTING ? "starting" : k == ST_STOPPING ? "stopping" : "down";
}

static int state_text(char *b, size_t n, const state_t *s) {
    return snprintf(b, n, "state=%s\nlink=%s\nmode=%s\npid=%ld\nstart=%llu\ninterface=%s\naddress=%s\nssid=%s\nsince=%ld\nband=%s\n",
                    kind_name(s->kind), s->link, s->mode, s->pid, s->start, s->ifname, s->address, s->ssid, s->since, s->band);
}

static int state_store(const state_t *s, int exclusive) {
    char p[NET_PATH_MAX], tmp[NET_PATH_MAX + 24], text[1024];
    int len = state_text(text, sizeof text, s);
    if (len < 0 || (size_t)len >= sizeof text) return -1;
    state_path(p, sizeof p);
    snprintf(tmp, sizeof tmp, "%s.%d.tmp", p, (int)getpid());
    if (sys_write(tmp, 0644, text, (size_t)len) < 0) return -1;
    /* the file appears complete or not at all: link() fails with EEXIST where rename() would replace */
    int rc = exclusive ? link(tmp, p) : rename(tmp, p);
    int e = errno;
    if (rc < 0 || exclusive) unlink(tmp);
    if (rc == 0) status_publish();
    errno = e;
    return rc;
}

/* One `up` or `down` at a time decides what the state file means: a stale state is removed and a new one
 * created under this lock, so two callers cannot both reserve the link; the holder publishes itself and marks
 * its teardown under it too. ms: how long to wait (0 one try, -1 no limit); stoppable: a stop gives up.
 * -1 when not taken. */
static int lock_take(int ms, int stoppable) {
    char p[NET_PATH_MAX + 8];
    state_path(p, sizeof p);
    strncat(p, ".lock", sizeof p - strlen(p) - 1);
    int fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    long long end = sys_ms() + ms;
    while (flock(fd, LOCK_EX | LOCK_NB) < 0) {
        if ((errno != EWOULDBLOCK && errno != EINTR) || (stoppable && g_stop) || (ms >= 0 && sys_ms() >= end)) {
            close(fd);
            return -1;
        }
        usleep(20000);
    }
    return fd;
}

static void state_remove(void) {
    char p[NET_PATH_MAX];
    state_path(p, sizeof p);
    unlink(p);
    status_publish();
}

static void install_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
}

static void print_state(const state_t *s, const char *extra) {
    char b[1024];
    state_text(b, sizeof b, s);
    fputs(b, stdout);
    if (extra) fputs(extra, stdout);
    fflush(stdout);
}

/* Before its teardown the holder makes sure the link is still its own (else a down or a newer up has it:
 * touch nothing) and marks it stopping, so that an up meanwhile waits for the teardown instead of reporting
 * the link. A down that signalled it holds the lock and has marked it already. */
static int holder_release(const state_t *me) {
    long long end = sys_ms() + TG_NETWORK_STOP_WAIT_MS;
    for (;;) {
        state_t cur;
        if (!state_names(me, &cur)) return 0;
        if (cur.kind == ST_STOPPING) return 1;
        int lock = lock_take(0, 0);
        if (lock >= 0) {
            int mine = state_names(me, &cur);
            if (mine) {
                cur.kind = ST_STOPPING;
                state_store(&cur, 0);
            }
            close(lock);
            return mine;
        }
        if (sys_ms() >= end) return 1;
        usleep(20000);
    }
}

static void up_again(void) {
    char self[NET_PATH_MAX];
    ssize_t len = readlink("/proc/self/exe", self, sizeof self - 1);
    if (len <= 0) {
        say("cannot bring the link up with the new settings: %s", strerror(errno));
        return;
    }
    self[len] = 0;
    if (fork() == 0) {
        execl(self, TG_NETWORK_MOD, "up", (char *)NULL);
        _exit(127);
    }
}

static void hold(const state_t *me, const net_link_t *link, const net_cfg_t *cfg, const net_cfg_t *asked) {
    sys_stop_on(&g_stop);
    long long next = sys_ms() + TG_NETWORK_HOLD_POLL_MS;
    net_cfg_t now = *asked;
    int changed = 0;
    while (!g_stop) {
        sys_nap(200);
        if (g_stop || sys_ms() < next) continue;
        next = sys_ms() + TG_NETWORK_HOLD_POLL_MS;
        state_t cur;
        if (!state_names(me, &cur)) _exit(0);
        net_config(&now);
        if (!net_cfg_same(asked, &now)) {
            say("%s %s: the settings changed (mode %s), taking it down%s", me->link, me->mode, mode_name(now.mode),
                now.mode == NET_OFF ? "" : " to bring it up with them");
            changed = 1;
            break;
        }
        char why[160];
        if (!link->alive(cfg, why, sizeof why)) {
            say("%s %s: %s, taking it down", me->link, me->mode, why);
            failure_store(1);
            break;
        }
        status_publish();
    }
    if (holder_release(me)) {
        link->down();
        state_t cur;
        if (state_names(me, &cur)) state_remove();
        if (changed && !g_stop && now.mode != NET_OFF) up_again();
    }
    _exit(0);
}

/* The child publishes itself as the holder under the lock, and only while the state still names the starter:
 * a down that came meanwhile has marked it stopping or removed it. Otherwise it undoes the link (under the lock
 * when it has it) before it answers, so the starter stays the owner until the rollback is done. */
static int handoff(const state_t *mine, const state_t *starter, const net_link_t *link) {
    long long end = sys_ms() + TG_NETWORK_STOP_WAIT_MS;
    for (;;) {
        int lock = lock_take(0, 0);
        state_t cur;
        int ours = state_read(&cur) == ST_STARTING && same_holder(&cur, starter);
        if (lock >= 0 && ours && state_store(mine, 0) == 0) {
            close(lock);
            return 0;
        }
        if (lock >= 0 || !ours || sys_ms() >= end) {
            link->down();
            if (lock >= 0 && ours) state_remove();
            if (lock >= 0) close(lock);
            return -1;
        }
        usleep(20000);
    }
}

/* The child died before it answered: whatever it brought up or published is undone, unless the state names
 * someone else by now. */
static void handoff_lost(pid_t child, const state_t *starter, const net_link_t *link) {
    waitpid(child, NULL, 0);
    int lock = lock_take(TG_NETWORK_STOP_WAIT_MS, 0);
    if (lock < 0) return;
    state_t cur;
    int k = state_read(&cur);
    if (k == ST_NONE || same_holder(&cur, starter) || cur.pid == child) {
        link->down();
        state_remove();
    }
    close(lock);
}

static int up_once(const char *want) {
    net_cfg_t cfg;
    state_t s;
    install_handlers();
    log_open();
    char dir[NET_PATH_MAX];
    sys_run_path(dir, sizeof dir, "");
    sys_mkdirs(dir, 0771);
    for (int tries = 0;; tries++) {
        int lock = lock_take(-1, 1);
        if (lock < 0) {
            say(g_stop ? "stopped" : "cannot lock the network state: %s", strerror(errno));
            return EXIT_FAIL;
        }
        int k = state_live(&s);
        if (k == ST_UP) {
            close(lock);
            if (want && strcmp(want, s.mode)) {
                say("already up as %s: run `network down` before `network up %s`", s.mode, want);
                return EXIT_FAIL;
            }
            print_state(&s, "changed=0\n");
            return 0;
        }
        if (k == ST_STARTING || k == ST_STOPPING) {
            close(lock);
            long long end = sys_ms() + TG_NETWORK_UP_MS;
            while (((k = state_live(&s)) == ST_STARTING || k == ST_STOPPING) && sys_ms() < end && !g_stop) sys_nap(200);
            if (g_stop) return EXIT_FAIL;
            if (k == ST_STARTING || k == ST_STOPPING) {
                say("another network up or down (pid %ld) did not finish within %d s", s.pid, TG_NETWORK_UP_MS / 1000);
                return EXIT_FAIL;
            }
            continue;
        }
        if (tries > 20) {
            close(lock);
            return EXIT_FAIL;
        }
        net_config(&cfg);
        const net_cfg_t asked = cfg;
        if (want) net_config_mode(&cfg, mode_parse(want));
        const net_link_t *link = link_of(cfg.mode);
        if (!link) {
            close(lock);
            say("mode is off: set Mode in the Network settings, or run `network up ap` or `network up join`");
            return EXIT_OFF;
        }
        state_t mine = { .kind = ST_STARTING, .pid = getpid(), .start = proc_start("/proc", getpid()), .since = (long)time(NULL) };
        snprintf(mine.link, sizeof mine.link, "%s", link->name);
        snprintf(mine.mode, sizeof mine.mode, "%s", mode_name(cfg.mode));
        snprintf(mine.ssid, sizeof mine.ssid, "%s", cfg.ssid);
        snprintf(mine.band, sizeof mine.band, "%s", band_name(cfg.band));
        if (state_store(&mine, 1) < 0) {
            state_t other;
            if (errno == EEXIST && state_live(&other) == ST_NONE) state_remove();
            close(lock);
            continue;
        }
        close(lock);
        const state_t starter = mine;
        char err[400];
        net_addr_t addr;
        int rc = link->up(&cfg, &g_stop, &addr, err, sizeof err);
        if (rc == 0 && g_stop) {
            link->down();
            rc = -1;
        }
        if (rc) {
            state_remove();
            say("%s", g_stop ? "stopped while the link came up" : err);
            return EXIT_FAIL;
        }
        snprintf(mine.ifname, sizeof mine.ifname, "%s", addr.ifname);
        snprintf(mine.address, sizeof mine.address, "%s", addr.ip);
        mine.kind = ST_UP;
        sigset_t stopsig, before;
        sigemptyset(&stopsig);
        sigaddset(&stopsig, SIGTERM);
        sigaddset(&stopsig, SIGINT);
        sigprocmask(SIG_BLOCK, &stopsig, &before);
        if (g_stop) {
            link->down();
            state_remove();
            say("stopped while the link came up");
            return EXIT_FAIL;
        }
        int pfd[2];
        if (pipe2(pfd, O_CLOEXEC) < 0) {
            link->down();
            state_remove();
            say("pipe: %s", strerror(errno));
            return EXIT_FAIL;
        }
        pid_t pid = fork();
        if (pid < 0) {
            link->down();
            state_remove();
            say("fork: %s", strerror(errno));
            return EXIT_FAIL;
        }
        if (pid == 0) {
            setsid();
            int nul = open("/dev/null", O_RDWR);
            if (nul >= 0) {
                dup2(nul, 0);
                dup2(nul, 1);
                dup2(nul, 2);
            }
            mine.pid = getpid();
            mine.start = proc_start("/proc", getpid());
            unsigned long long ack = mine.start && handoff(&mine, &starter, link) == 0 ? mine.start : 0;
            if (!mine.start) link->down();
            if (write(pfd[1], &ack, sizeof ack) < 0) {}
            close(pfd[1]);
            if (!ack) _exit(1);
            sigprocmask(SIG_SETMASK, &before, NULL);
            hold(&mine, link, &cfg, &asked);
        }
        close(pfd[1]);
        unsigned long long holder = 0;
        ssize_t got;
        while ((got = read(pfd[0], &holder, sizeof holder)) < 0 && errno == EINTR) {}
        close(pfd[0]);
        if (got != (ssize_t)sizeof holder || !holder) {
            if (got != (ssize_t)sizeof holder) handoff_lost(pid, &starter, link);
            say("the process that holds the link up did not start");
            return EXIT_FAIL;
        }
        sigprocmask(SIG_SETMASK, &before, NULL);
        if (g_stop) {
            kill(pid, SIGTERM);
            for (long long end = sys_ms() + TG_NETWORK_STOP_WAIT_MS; sys_ms() < end && waitpid(pid, NULL, WNOHANG) == 0;) usleep(50000);
            say("stopped while the link came up");
            return EXIT_FAIL;
        }
        mine.pid = pid;
        mine.start = holder;
        say("up %s %s on %s, address %s", mine.link, mine.mode, mine.ifname, mine.address);
        print_state(&mine, "changed=1\n");
        return 0;
    }
}

/* a failure is kept only while no link is up: "already up" is not one */
static int cmd_up(const char *want) {
    int rc = up_once(want);
    state_t s;
    if (rc == 0 || state_live(&s) == ST_NONE) failure_store(rc != 0);
    return rc;
}

/* want: release only the link that holder (pid and start time, as `up` printed them) still holds; NULL: the
 * link, whoever holds it. The check is made under the lock, so a replacement link is never taken down. */
static int cmd_down(const state_t *want) {
    state_t s;
    install_handlers();
    log_open();
    int lock = lock_take(-1, 1);    /* best effort: without a run directory there is nothing to serialize */
    int k = state_live(&s);
    if (want && (k == ST_NONE || !same_holder(&s, want))) {
        if (k == ST_NONE) say("no link is up: nothing to release");
        else say("the link is held by %ld:%llu now, not %ld:%llu: left up", s.pid, s.start, want->pid, want->start);
        if (lock >= 0) close(lock);
        puts("changed=0");
        return 0;
    }
    if (k != ST_NONE) {
        if (k != ST_STOPPING) {
            s.kind = ST_STOPPING;
            state_store(&s, 0);
        }
        kill((pid_t)s.pid, SIGTERM);
        long long end = sys_ms() + TG_NETWORK_STOP_WAIT_MS;
        while (proc_is_holder(&s) && sys_ms() < end) usleep(50000);
        if (proc_is_holder(&s)) kill((pid_t)s.pid, SIGKILL);
    } else if (s.kind != ST_NONE && s.ifname[0]) {
        const net_link_t *l = link_named(s.link);
        if (l) l->adopt(s.ifname);
    }
    links_down();
    state_remove();
    if (lock >= 0) close(lock);
    puts(want ? "changed=1" : k != ST_NONE ? "down" : "already down");
    return 0;
}

/* --holder=<pid>:<start> */
static int parse_holder(const char *arg, state_t *want) {
    static const char opt[] = "--holder=";
    memset(want, 0, sizeof *want);
    if (strncmp(arg, opt, sizeof opt - 1)) return -1;
    const char *p = arg + sizeof opt - 1;
    char *end;
    if (!isdigit((unsigned char)*p)) return -1;
    want->pid = strtol(p, &end, 10);
    if (*end != ':' || !isdigit((unsigned char)end[1])) return -1;
    p = end + 1;
    want->start = strtoull(p, &end, 10);
    return *end || want->pid <= 1 || !want->start ? -1 : 0;
}

static void json_text(const char *k, const char *v, const char *sep) {
    if (!*v) {
        printf("\"%s\":null%s", k, sep);
        return;
    }
    printf("\"%s\":\"", k);
    for (const unsigned char *p = (const unsigned char *)v; *p; p++) {
        if (*p == '"' || *p == '\\') printf("\\%c", *p);
        else if (*p < 0x20) printf("\\u%04x", *p);
        else putchar(*p);
    }
    printf("\"%s", sep);
}

static void json_int(const char *k, int has, long v) {
    if (has) printf("\"%s\":%ld,", k, v);
    else printf("\"%s\":null,", k);
}

/* the band the link came up with (the state's), else the configured one */
static wifi_band_t band_now(const state_t *s, const net_cfg_t *cfg) {
    wifi_band_t b = cfg->band;
    if (s->kind != ST_NONE) band_parse(s->band, &b);
    return b;
}

/* the radio's place: the band setting, what it allows (null: anything), where it is and why that is a bad place */
static void json_band(wifi_band_t b, const wifi_signal_t *g) {
    int f[WIFI_FREQS_MAX], n = band_freqs(b, f);
    char warn[160];
    json_text("band_setting", band_name(b), ",");
    if (n) {
        printf("\"allowed_mhz\":[");
        for (int i = 0; i < n; i++) printf("%s%d", i ? "," : "", f[i]);
        printf("],");
    } else {
        printf("\"allowed_mhz\":null,");
    }
    json_text("band", g->band, ",");
    json_int("channel", g->channel > 0, g->channel);
    json_int("freq_mhz", g->freq_mhz > 0, g->freq_mhz);
    json_text("band_warning", g->freq_mhz > 0 && band_warning(g->lo_mhz, g->hi_mhz, warn, sizeof warn) ? warn : "", ",");
}

static int is_wifi(const state_t *s) { return s->kind == ST_UP && !strcmp(s->link, "wifi"); }

static void last_failure(char *out, size_t n) {
    char p[NET_PATH_MAX];
    sys_run_path(p, sizeof p, NET_FAILURE_FILE);
    int len = sys_read(p, out, n);
    if (len < 0) len = 0;
    while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r')) len--;
    out[len] = 0;
}

/* dnsmasq.leases: "<expiry> <mac> <ip> <hostname|*> <client id>" */
static int hotspot_clients(char out[][64], int max) {
    char p[NET_PATH_MAX], text[2048];
    sys_run_path(p, sizeof p, "dnsmasq.leases");
    if (sys_read(p, text, sizeof text) <= 0) return 0;
    int n = 0;
    for (char *l = strtok(text, "\n"); l && n < max; l = strtok(NULL, "\n")) {
        char ip[INET_ADDRSTRLEN] = "", host[48] = "";
        if (sscanf(l, "%*s %*s %15s %47s", ip, host) < 1 || !*ip) continue;
        if (!strcmp(host, "*")) host[0] = 0;
        snprintf(out[n++], 64, "%s%s%s", ip, *host ? " " : "", host);
    }
    return n;
}

/* the hotspot's devices as status lines: complete ARP rows on its interface, named from dnsmasq's leases */
static int ap_devices(const char *ifname, char *out, size_t n) {
    char p[NET_PATH_MAX], arp[4096], leases[NET_CLIENTS_MAX][64];
    int nl = hotspot_clients(leases, NET_CLIENTS_MAX), count = 0;
    size_t at = 0;
    out[0] = 0;
    sys_path(p, sizeof p, "%s", TG_WIFI_PROC_ARP);
    if (sys_read(p, arp, sizeof arp) <= 0) return 0;
    for (char *s = NULL, *l = strtok_r(arp, "\n", &s); l; l = strtok_r(NULL, "\n", &s)) {
        char ip[48], type[16], flags[16], mac[32], mask[16], dev[32];
        if (sscanf(l, "%47s %15s %15s %31s %15s %31s", ip, type, flags, mac, mask, dev) != 6 || strcmp(dev, ifname) ||
            !(strtoul(flags, NULL, 16) & 2))
            continue;
        const char *name = "";
        for (int i = 0; i < nl; i++) {
            size_t il = strlen(ip);
            if (!strncmp(leases[i], ip, il) && leases[i][il] == ' ') name = leases[i] + il + 1;
        }
        count++;
        if (at < n) at += (size_t)snprintf(out + at, n - at, "device=%s\t%s\n", ip, name);
    }
    return count;
}

/* the status file Home, its LIVE footer and the pills read (mod.json home, docs/mods.md): written by whoever
 * changes the state, and by the holder each poll for the signal and the hotspot's devices; only when it changed */
static void status_publish(void) {
    static char last[TG_HOME_STATUS_MAX];
    char text[TG_HOME_STATUS_MAX], fail[256], devices[1024] = "", p[NET_PATH_MAX];
    size_t n = 0;
    state_t s;
    net_cfg_t cfg;
    net_config(&cfg);
    int k = state_live(&s);
    int ap = k != ST_NONE ? !strcmp(s.mode, "ap") : cfg.mode == NET_AP;
    const char *net = ap ? "router" : "signal";
#define PUT(...) (n += (size_t)snprintf(text + n, n < sizeof text ? sizeof text - n : 0, __VA_ARGS__))
    if (k != ST_NONE) PUT("pid=%ld\nstart=%llu\n", s.pid, s.start);
    if (k == ST_UP && ap) {
        int nd = ap_devices(s.ifname, devices, sizeof devices);
        PUT("tone=green\nvalue=%s\ndetail=%s  ·  %d device%s\nshort=Hotspot\ntag=AP\nglyph=router\n"
            "pill=router green -\npill=person %s %d\n%s",
            s.ssid, *s.address ? s.address : "no address yet", nd, nd == 1 ? "" : "s", nd ? "green" : "grey", nd, devices);
    } else if (k == ST_UP) {
        int dbm = 0, have = wifi_rssi(s.ifname, &dbm);
        int bars = !have ? 1 : dbm >= -55 ? 4 : dbm >= -65 ? 3 : dbm >= -75 ? 2 : 1;
        const char *tone = have && dbm < TG_NETWORK_WEAK_DBM ? "amber" : "green";
        char sig[24] = "";
        if (have) snprintf(sig, sizeof sig, "  ·  %d dBm", (dbm - 2) / 5 * 5);
        PUT("tone=%s\nvalue=Joined %s\ndetail=%s%s\nshort=Joined\ntag=JOIN\nglyph=signal\nlevel=%d\n"
            "pill=signal %s - %d\npill=person grey -\n",
            tone, s.ssid, *s.address ? s.address : "no address yet", sig, bars, tone, bars);
    } else if (k != ST_NONE) {
        int starting = k == ST_STARTING;
        PUT("tone=amber\nvalue=%s\nshort=%s\nglyph=%s\nlevel=1\npill=%s amber - 1\npill=person grey -\n",
            starting ? (ap ? "Starting hotspot…" : "Connecting…") : "Turning off…", starting ? "Starting" : "Stopping",
            net, net);
    } else if (last_failure(fail, sizeof fail), cfg.mode != NET_OFF && *fail) {
        PUT("tone=red\nvalue=Failed\ndetail=%s\nshort=Failed\ntag=FAILED\nglyph=fault\npill=fault red -\npill=person grey -\n",
            fail);
    } else {
        PUT("tone=grey\nvalue=Off\ndetail=Mode is %s\nshort=Off\nglyph=%s\nlevel=1\npill=%s grey - 1\npill=person grey -\n",
            cfg.mode == NET_AP ? "hotspot" : cfg.mode == NET_JOIN ? "join" : "off", net, net);
    }
#undef PUT
    if (n >= sizeof text || !strcmp(text, last)) return;
    sys_run_path(p, sizeof p, TG_HOME_STATUS);
    if (tg_status_store(p, text) == 0) memcpy(last, text, n + 1);
}

void net_summary(net_summary_t *o) {
    state_t s;
    memset(o, 0, sizeof *o);
    int k = state_live(&s);
    if (k == ST_NONE) memset(&s, 0, sizeof s);
    s.kind = k;
    if (k == ST_UP && !wifi_dry_run()) {
        char now[INET_ADDRSTRLEN];
        if (iface_addr(s.ifname, now, sizeof now) == 0) snprintf(s.address, sizeof s.address, "%s", now);
        else s.address[0] = 0;
    }
    o->state = kind_name(k);
    snprintf(o->link, sizeof o->link, "%s", s.link);
    snprintf(o->mode, sizeof o->mode, "%s", s.mode);
    snprintf(o->ifname, sizeof o->ifname, "%s", s.ifname);
    snprintf(o->address, sizeof o->address, "%s", s.address);
    snprintf(o->ssid, sizeof o->ssid, "%s", s.ssid);
    o->since = s.since;
    net_config(&o->cfg);
    o->band = band_now(&s, &o->cfg);
    if (is_wifi(&s)) wifi_signal(s.mode, s.ifname, NULL, &o->sig);
    net_cfg_problem(&o->cfg, o->problem, sizeof o->problem);
    if (k != ST_UP) last_failure(o->last_error, sizeof o->last_error);
    if (k == ST_UP && !strcmp(s.mode, "ap")) o->nclients = hotspot_clients(o->clients, NET_CLIENTS_MAX);
    o->screencast = proc_find("screencast_brid") > 0;
    /* the page reads this every refresh: a mode changed from the PC while the link is down shows on Home too */
    status_publish();
}

static int cmd_status(int json) {
    if (!json) {
        state_t s;
        net_cfg_t cfg;
        int k = state_live(&s);
        if (k == ST_NONE) memset(&s, 0, sizeof s);
        s.kind = k;
        if (k == ST_UP && !wifi_dry_run()) {
            char now[INET_ADDRSTRLEN];
            if (iface_addr(s.ifname, now, sizeof now) == 0) snprintf(s.address, sizeof s.address, "%s", now);
            else s.address[0] = 0;
        }
        net_config(&cfg);
        char extra[64];
        snprintf(extra, sizeof extra, "configured=%s\n", mode_name(cfg.mode));
        print_state(&s, extra);
        return 0;
    }
    net_summary_t m;
    net_summary(&m);
    const char *configured = mode_name(m.cfg.mode);
    state_t s;
    int k = state_live(&s);
    putchar('{');
    json_text("state", m.state, ",");
    json_text("link", m.link, ",");
    json_text("mode", m.mode, ",");
    json_int("pid", k != ST_NONE, s.pid);
    json_text("interface", m.ifname, ",");
    json_text("address", m.address, ",");
    json_text("ssid", m.ssid, ",");
    json_int("since", k != ST_NONE, m.since);
    json_band(m.band, &m.sig);
    json_text("problem", m.problem, ",");
    json_text("last_error", m.last_error, ",");
    printf("\"clients\":[");
    for (int i = 0; i < m.nclients; i++) {
        putchar('"');
        for (const char *c = m.clients[i]; *c; c++) if (*c != '"' && *c != '\\' && (unsigned char)*c >= 0x20) putchar(*c);
        printf("\"%s", i + 1 < m.nclients ? "," : "");
    }
    printf("],\"screencast\":%s,", m.screencast ? "true" : "false");
    json_text("configured", configured, "}\n");
    return 0;
}

/* always JSON; the Wi-Fi fields are null on another link */
static int cmd_signal(const char *peer) {
    state_t s;
    wifi_signal_t g;
    net_cfg_t cfg;
    int k = state_live(&s);
    if (k == ST_NONE) memset(&s, 0, sizeof s);
    s.kind = k;
    memset(&g, 0, sizeof g);
    if (is_wifi(&s)) wifi_signal(s.mode, s.ifname, peer, &g);
    else snprintf(g.error, sizeof g.error, "%s", k == ST_UP ? "not a Wi-Fi link" : "the link is down");
    net_config(&cfg);
    putchar('{');
    json_text("link", k == ST_UP ? s.link : "", ",");
    json_text("mode", k == ST_UP ? s.mode : "", ",");
    json_band(band_now(&s, &cfg), &g);
    json_int("rssi_dbm", g.have_rssi, g.rssi);
    json_int("link_mbps", g.link_mbps > 0, g.link_mbps);
    json_text("signal_error", g.error, "}\n");
    return 0;
}

static int peer_ok(const char *p) {
    size_t n = strlen(p);
    return n > 0 && n < 16 && strspn(p, "0123456789.") == n;
}

static int cmd_toggle(void) {
    state_t s;
    return state_live(&s) != ST_NONE ? cmd_down(NULL) : cmd_up(NULL);
}

/* after the mode changed (the Home row's Left/Right): a link that is up follows the change by itself (its holder),
 * a link that is down comes up in the new mode; mode off leaves it down */
static int cmd_apply(void) {
    state_t s;
    net_cfg_t cfg;
    net_config(&cfg);
    if (state_live(&s) != ST_NONE || cfg.mode == NET_OFF) {
        status_publish();
        return 0;
    }
    return cmd_up(NULL);
}

int net_cli(int argc, char **argv) {
    const char *cmd = argc > 1 ? argv[1] : "";
    if (!strcmp(cmd, "up") && argc == 2) return cmd_up(NULL);
    if (!strcmp(cmd, "up") && argc == 3 && (!strcmp(argv[2], "ap") || !strcmp(argv[2], "join"))) return cmd_up(argv[2]);
    if (!strcmp(cmd, "down") && argc == 2) return cmd_down(NULL);
    state_t want;
    if (!strcmp(cmd, "down") && argc == 3 && parse_holder(argv[2], &want) == 0) return cmd_down(&want);
    if (!strcmp(cmd, "toggle") && argc == 2) return cmd_toggle();
    if (!strcmp(cmd, "apply") && argc == 2) return cmd_apply();
    if (!strcmp(cmd, "status") && argc == 2) return cmd_status(0);
    if (!strcmp(cmd, "status") && argc == 3 && !strcmp(argv[2], "--json")) return cmd_status(1);
    if (!strcmp(cmd, "signal")) {
        const char *peer = NULL;
        int json = 0, ok = 1;
        for (int i = 2; i < argc && ok; i++) {
            if (!strcmp(argv[i], "--json") && !json) json = 1;
            else if (!strcmp(argv[i], "--peer") && !peer && i + 1 < argc && peer_ok(argv[i + 1])) peer = argv[++i];
            else ok = 0;
        }
        if (ok) return cmd_signal(peer);
    }
    fprintf(stderr, "usage: network up [ap|join] | down [--holder=PID:START] | status [--json] | signal [--json] [--peer <ip>] | toggle | apply\n");
    return EXIT_USAGE;
}
