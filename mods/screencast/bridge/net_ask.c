// SPDX-License-Identifier: AGPL-3.0-or-later
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "net_ask.h"
#include "tg_contract.h"

/* Allow the Network contract's whole cold join, with time for it to report a failure and unwind. */
#define ASK_MS (TG_NETWORK_UP_MS + TG_NETWORK_STOP_WAIT_MS)
/* `status` takes no lock and changes nothing: one that has not answered within a poll interval is killed */
#define STATUS_MS TG_NETWORK_HOLD_POLL_MS
#define OUT_MAX 2048
/* how long a SIGKILLed child gets to be collected */
#define KILL_REAP_MS 500

extern char **environ;

static long long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

int conf_value(const char *text, const char *key, char *out, size_t n) {
    size_t kl = strlen(key);
    for (const char *l = text; *l;) {
        if (!strncmp(l, key, kl) && l[kl] == '=') {
            size_t len = strcspn(l + kl + 1, "\r\n");
            if (len >= n) len = n - 1;
            memcpy(out, l + kl + 1, len);
            out[len] = 0;
            return 1;
        }
        const char *nl = strchr(l, '\n');
        if (!nl) break;
        l = nl + 1;
    }
    return 0;
}

/* ours, with the network mod's run dir and config instead of Screen Cast's */
static char **child_env(void) {
    static char mod[] = "TG_MOD_ID=" TG_NETWORK_MOD;
    static char run[400], cfg[400];
    const char *root = getenv("TG_RUN_ROOT"), *cf = getenv("TG_CONFIG_FILE");
    snprintf(run, sizeof run, "TG_RUN_DIR=%s/" TG_NETWORK_MOD, root && *root ? root : TG_PATH_RUN);
    if (cf && *cf && strrchr(cf, '/')) snprintf(cfg, sizeof cfg, "TG_CONFIG_FILE=%.*s/" TG_NETWORK_MOD ".conf", (int)(strrchr(cf, '/') - cf), cf);
    else snprintf(cfg, sizeof cfg, "TG_CONFIG_FILE=%s/" TG_NETWORK_MOD ".conf", TG_PATH_CONFIG);
    int n = 0;
    while (environ[n]) n++;
    char **env = calloc((size_t)n + 4, sizeof *env);
    if (!env) return NULL;
    int k = 0;
    for (int i = 0; i < n; i++)
        if (strncmp(environ[i], "TG_RUN_DIR=", 11) && strncmp(environ[i], "TG_CONFIG_FILE=", 15) && strncmp(environ[i], "TG_MOD_ID=", 10))
            env[k++] = environ[i];
    env[k++] = mod;
    env[k++] = run;
    env[k++] = cfg;
    return env;
}

/* `network <arg> [arg2]` as a child whose stdout and stderr go to the pipe whose read end is pfd[0]: its pid, or -1 */
static pid_t spawn_ask(const char *arg, const char *arg2, int pfd[2]) {
    const char *override = getenv("TG_NETWORK_BIN");
    const char *path = override && *override ? override : TG_PATH_CURRENT "/" TG_NETWORK_BIN;
    char **env = child_env();
    if (!env || pipe2(pfd, O_CLOEXEC) < 0) {
        free(env);
        return -1;
    }
    char *argv[] = { (char *)path, (char *)arg, (char *)arg2, NULL };
    /* A stop that reached the child before execve would run the caller's handler there and be lost: the
     * child starts with the stop signals at their defaults, and a pending one then ends it before it runs. */
    sigset_t stops, old, none;
    sigemptyset(&stops);
    sigaddset(&stops, SIGTERM);
    sigaddset(&stops, SIGINT);
    sigemptyset(&none);
    sigprocmask(SIG_BLOCK, &stops, &old);
    pid_t pid = fork();
    if (pid == 0) {
        signal(SIGTERM, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        sigprocmask(SIG_SETMASK, &none, NULL);
        int nul = open("/dev/null", O_RDONLY);
        if (nul >= 0) dup2(nul, 0);
        dup2(pfd[1], 1);
        dup2(pfd[1], 2);
        execve(path, argv, env);
        dprintf(2, "network: cannot run %s: %s\n", path, strerror(errno));
        _exit(127);
    }
    sigprocmask(SIG_SETMASK, &old, NULL);
    free(env);
    close(pfd[1]);
    if (pid < 0) {
        close(pfd[0]);
        return -1;
    }
    return pid;
}

/* waitpid without blocking, for at most ms: pid when collected, 0 when it is still there, -1 when it is not ours */
static pid_t reap_for(pid_t pid, int *status, int ms) {
    long long end = now_ms() + ms;
    for (;;) {
        pid_t w = waitpid(pid, status, WNOHANG);
        if (w != 0 && !(w < 0 && errno == EINTR)) return w;
        if (now_ms() >= end) return 0;
        usleep(5000);
    }
}

/* `network <arg> [arg2]`: stdout and stderr (whose lines start with "network: ") in out; the exit status, or -1.
 * Past ms, or on a stop, the program gets SIGTERM and grace_ms to unwind before SIGKILL. */
static int ask(const char *arg, const char *arg2, const volatile sig_atomic_t *stop, char *out, size_t n, int ms, int grace_ms) {
    out[0] = 0;
    if (stop && *stop) return -1;
    int pfd[2];
    pid_t pid = spawn_ask(arg, arg2, pfd);
    if (pid < 0) return -1;
    size_t len = 0;
    int termed = 0, eof = 0, status = 0, gone = 0;
    pid_t w = 0;
    long long end = now_ms() + ms, killat = 0;
    for (;;) {
        struct pollfd pf = { eof ? -1 : pfd[0], POLLIN, 0 };
        /* after EOF the child is only exiting: do not sleep a whole interval for it */
        int r = poll(&pf, 1, eof ? 2 : 100);
        if (r > 0 && (pf.revents & (POLLIN | POLLHUP))) {
            char discard[256];
            size_t left = n - 1 - len;
            ssize_t got = read(pfd[0], left ? out + len : discard, left ? left : sizeof discard);
            if (got > 0 && left) len += (size_t)got;
            else if (got == 0) eof = 1;
        }
        if (eof) {
            w = waitpid(pid, &status, WNOHANG);
            if (w == pid || (w < 0 && errno != EINTR)) {
                gone = 1;
                break;
            }
        }
        long long t = now_ms();
        if (!termed && ((stop && *stop) || t >= end)) {
            kill(pid, SIGTERM);
            termed = 1;
            killat = t + grace_ms;
        }
        if (termed && t >= killat) {
            kill(pid, SIGKILL);
            break;
        }
    }
    close(pfd[0]);
    out[len] = 0;
    /* only reached unreaped after the SIGKILL: a child stuck in the kernel must not hold the caller (the bridge, and
     * with it bridge.lock) past the bound. It stays a child, collected by init when the bridge exits. */
    if (!gone && (w = reap_for(pid, &status, KILL_REAP_MS)) != pid)
        fprintf(stderr, "[screencast] network %s (pid %d) does not exit after SIGKILL: left\n", arg, (int)pid);
    return w == pid && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

int net_wanted(void) {
    char out[OUT_MAX], v[32];
    if (ask("status", NULL, NULL, out, sizeof out, STATUS_MS, 0) != 0) return 0;
    /* a link that is stopping is not one an up can borrow: without a mode, that up would fail */
    if (conf_value(out, "state", v, sizeof v) && (!strcmp(v, "up") || !strcmp(v, "starting"))) return 1;
    return conf_value(out, "configured", v, sizeof v) && strcmp(v, "off");
}

int net_ask_up(const volatile sig_atomic_t *stop, net_link_t *link, char *err, size_t n) {
    char out[OUT_MAX], v[64];
    memset(link, 0, sizeof *link);
    int rc = ask("up", NULL, stop, out, sizeof out, ASK_MS, TG_NETWORK_STOP_WAIT_MS);
    conf_value(out, "interface", link->ifname, sizeof link->ifname);
    conf_value(out, "address", link->ip, sizeof link->ip);
    conf_value(out, "link", link->link, sizeof link->link);
    conf_value(out, "mode", link->mode, sizeof link->mode);
    link->changed = conf_value(out, "changed", v, sizeof v) && !strcmp(v, "1");
    char pid[16] = "", start[32] = "";
    if (conf_value(out, "pid", pid, sizeof pid) && conf_value(out, "start", start, sizeof start))
        snprintf(link->holder, sizeof link->holder, "%s:%s", pid, start);
    struct in_addr addr;
    if ((stop && *stop) || rc != 0 || !link->ifname[0] || inet_pton(AF_INET, link->ip, &addr) != 1 ||
        !addr.s_addr || !link->holder[0]) {
        /* The program can publish its holder just before cancellation. A borrowed or replacement
         * link must survive even when we never get as far as binding the listener. */
        int released = net_ask_release(link);
        const char *reason = strstr(out, "network: ");
        if (stop && *stop) snprintf(err, n, "cancelled%s", released < 0 ? "; could not release the network link" : "");
        else if (rc != 0 && reason) snprintf(err, n, "%.*s", (int)strcspn(reason + 9, "\r\n"), reason + 9);
        else if (rc != 0) snprintf(err, n, "the network program failed (exit %d)", rc);
        else snprintf(err, n, "incomplete network up response%s", released < 0 ? "; could not release the network link" : "");
        return -1;
    }
    return 0;
}

int net_probe_start(net_probe_t *p) {
    memset(p, 0, sizeof *p);
    p->fd = -1;
    int pfd[2];
    pid_t pid = spawn_ask("status", NULL, pfd);
    if (pid <= 0) return -1;
    p->pid = pid;
    p->fd = pfd[0];
    fcntl(p->fd, F_SETFL, O_NONBLOCK);
    p->end = now_ms() + STATUS_MS;
    return 0;
}

int net_probe_fd(const net_probe_t *p) { return p->fd; }

int net_probe_wait_ms(const net_probe_t *p) {
    long long left = p->end - now_ms();
    if (p->fd < 0 && left > 20) left = 20;
    return left < 0 ? 0 : (int)left;
}

static int probe_end(net_probe_t *p, int held) {
    if (p->fd >= 0) close(p->fd);
    p->fd = -1;
    p->pid = 0;
    p->killed = 0;
    return held;
}

void net_probe_kill(net_probe_t *p) {
    if (p->pid <= 0) return;
    if (p->fd >= 0) close(p->fd);
    p->fd = -1;
    if (!p->killed) kill(p->pid, SIGKILL);
    p->killed = 1;
}

int net_probe_reap(net_probe_t *p, int ms) {
    if (p->pid > 0) {
        pid_t w = reap_for(p->pid, NULL, ms);
        if (w == 0) return 0;
        probe_end(p, 0);
    }
    return 1;
}

int net_probe_step(net_probe_t *p, const net_link_t *link) {
    if (p->killed) {
        net_probe_reap(p, 0);
        return 0;
    }
    while (p->fd >= 0) {
        char discard[256];
        size_t left = sizeof p->out - 1 - p->len;
        ssize_t got = read(p->fd, left ? p->out + p->len : discard, left ? left : sizeof discard);
        if (got > 0) {
            if (left) p->len += (size_t)got;
        } else if (got == 0 || (errno != EAGAIN && errno != EINTR)) {
            close(p->fd);
            p->fd = -1;
        } else break;
    }
    int status = 0;
    pid_t w = p->fd < 0 ? waitpid(p->pid, &status, WNOHANG) : 0;
    if (w == 0 && now_ms() >= p->end) {
        /* no lock and no change to wait for: a status that has not answered in an interval is not an answer, and
         * the grant is lost now: the process is reaped without waiting, whenever it dies (it may be stuck in the kernel) */
        net_probe_kill(p);
        net_probe_reap(p, 0);
        return 0;
    }
    if (w == 0 || (w < 0 && errno == EINTR)) return -1;
    p->out[p->len] = 0;
    char v[16], pid[16], start[32], holder[sizeof link->holder];
    if (w != p->pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0 || !conf_value(p->out, "state", v, sizeof v) ||
        strcmp(v, "up") || !conf_value(p->out, "pid", pid, sizeof pid) || !conf_value(p->out, "start", start, sizeof start))
        return probe_end(p, 0);
    snprintf(holder, sizeof holder, "%s:%s", pid, start);
    return probe_end(p, !strcmp(holder, link->holder));
}

int net_ask_release(const net_link_t *link) {
    char out[OUT_MAX], arg[80], v[8];
    if (!link->changed) return 0;
    if (!link->holder[0]) return -1;
    snprintf(arg, sizeof arg, "--holder=%s", link->holder);
    if (ask("down", arg, NULL, out, sizeof out, TG_NETWORK_STOP_WAIT_MS, NET_RELEASE_MS - TG_NETWORK_STOP_WAIT_MS) != 0 || !conf_value(out, "changed", v, sizeof v)) return -1;
    return !strcmp(v, "1");
}
