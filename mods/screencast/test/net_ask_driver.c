// SPDX-License-Identifier: AGPL-3.0-or-later
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "net_ask.h"

/* linked with --wrap=kill,waitpid: a call on a nonpositive pid (every process, or this one's group) is counted and not
 * made; a SIGKILL to swallow_pid is not delivered, as for a process stuck in the kernel */
int __real_kill(pid_t pid, int sig);
pid_t __real_waitpid(pid_t pid, int *status, int options);
static int bad_calls;
static pid_t swallow_pid, last_swallowed;
static int swallow_all;       /* every child's SIGKILL: processes stuck in the kernel */
int __wrap_kill(pid_t pid, int sig) {
    if (pid <= 0) { bad_calls++; errno = ESRCH; return -1; }
    if (sig == SIGKILL && (pid == swallow_pid || (swallow_all && pid != getpid()))) { last_swallowed = pid; return 0; }
    return __real_kill(pid, sig);
}
pid_t __wrap_waitpid(pid_t pid, int *status, int options) {
    if (pid <= 0) { bad_calls++; errno = ECHILD; return -1; }
    return __real_waitpid(pid, status, options);
}

static long long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static volatile sig_atomic_t stop;
static void stopped(int sig) { (void)sig; stop = 1; }

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    if (!strcmp(argv[1], "wanted")) {
        printf("wanted=%d\n", net_wanted());
    } else if (!strcmp(argv[1], "up")) {
        net_link_t l;
        stop = argc == 3 && !strcmp(argv[2], "cancelled");
        signal(SIGTERM, stopped);
        char err[300];
        int rc = net_ask_up(&stop, &l, err, sizeof err);
        if (rc) printf("rc=%d err=%s\n", rc, err);
        else printf("rc=0 link=%s mode=%s if=%s ip=%s changed=%d holder=%s\n", l.link, l.mode, l.ifname, l.ip, l.changed, l.holder);
    } else if (!strcmp(argv[1], "release") && argc == 3) {
        net_link_t l = { .changed = 1 };
        snprintf(l.holder, sizeof l.holder, "%s", argv[2]);
        printf("release=%d\n", net_ask_release(&l));
    } else if (!strcmp(argv[1], "held") && argc == 3) {
        net_link_t l = { .changed = 1 };
        snprintf(l.holder, sizeof l.holder, "%s", argv[2]);
        net_probe_t p;
        int r = 0;
        if (net_probe_start(&p) == 0) {
            while ((r = net_probe_step(&p, &l)) < 0) {
                struct pollfd pf = { net_probe_fd(&p), POLLIN, 0 };
                poll(&pf, 1, net_probe_wait_ms(&p));
            }
        }
        printf("held=%d\n", r);
    } else if (!strcmp(argv[1], "spawnfail")) {
        struct rlimit rl = { 3, 3 };
        setrlimit(RLIMIT_NOFILE, &rl);
        net_probe_t p;
        int r = net_probe_start(&p);
        net_probe_kill(&p);
        int reaped = net_probe_reap(&p, 10);
        printf("start=%d reaped=%d bad_calls=%d\n", r, reaped, bad_calls);
    } else if (!strcmp(argv[1], "upstuck")) {
        net_link_t l;
        char err[300];
        swallow_all = 1;
        signal(SIGALRM, stopped);
        ualarm(200000, 0);
        long long t0 = now_ms();
        int rc = net_ask_up(&stop, &l, err, sizeof err);
        long long took = now_ms() - t0;
        /* only a child still unreaped is ours to kill: a reaped pid may already be someone else's */
        if (last_swallowed > 0 && __real_waitpid(last_swallowed, NULL, WNOHANG) == 0) {
            __real_kill(last_swallowed, SIGKILL);
            __real_waitpid(last_swallowed, NULL, 0);
        }
        printf("rc=%d err=%s took_ok=%d bad_calls=%d\n", rc, err, took >= 6000 && took < 9000, bad_calls);
    } else if (!strcmp(argv[1], "stuck")) {
        net_link_t l = { .changed = 1 };
        net_probe_t p;
        if (net_probe_start(&p) < 0) return 1;
        swallow_pid = p.pid;
        long long t0 = now_ms();
        int r;
        while ((r = net_probe_step(&p, &l)) < 0) {
            struct pollfd pf = { net_probe_fd(&p), POLLIN, 0 };
            poll(&pf, 1, net_probe_wait_ms(&p));
        }
        long long took = now_ms() - t0;
        int pid_kept = p.pid > 0, early = net_probe_reap(&p, 50);
        swallow_pid = 0;
        if (p.pid > 0) kill(p.pid, SIGKILL);
        int late = net_probe_reap(&p, 2000);
        printf("held=%d took_ok=%d pid_kept=%d reaped_while_stuck=%d reaped_after=%d bad_calls=%d\n", r, took >= 900 && took < 1500, pid_kept, early, late, bad_calls);
    } else return 2;
    return 0;
}
