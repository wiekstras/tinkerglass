// SPDX-License-Identifier: AGPL-3.0-or-later
/* Screen Cast asks the network mod for a link: it runs mods/network/bin/network (mods/network/README.md) and
 * reads its stdout. */
#ifndef TG_SCREENCAST_NET_ASK_H
#define TG_SCREENCAST_NET_ASK_H

#include <arpa/inet.h>
#include <net/if.h>
#include <signal.h>
#include <stddef.h>
#include <sys/types.h>

typedef struct {
    char ifname[IFNAMSIZ];
    char ip[INET_ADDRSTRLEN];
    char link[16];
    char mode[8];
    int changed;                /* this call brought it up */
    char holder[48];            /* "pid:start" of the link's holder process, the link instance this call got */
} net_link_t;

/* the link is up or coming up, or the network mod's mode is not off */
int net_wanted(void);
/* `network up`: 0 with *link, -1 with err. Cancellation does not start an up; if one already
 * acquired a holder when the stop arrived, its conditional release is attempted before returning. */
int net_ask_up(const volatile sig_atomic_t *stop, net_link_t *link, char *err, size_t n);
/* Is the link still held? `network status` runs as a child that never blocks the caller, bounded to a poll interval:
 * the caller polls net_probe_fd (when >= 0), waits at most net_probe_wait_ms, and calls net_probe_step until it is no
 * longer -1. Result: 1 the link is up under link's holder; 0 otherwise (down, stopping, another holder's after the
 * network mod gave it up, e.g. to DJI's Wi-Fi, or no answer: unverified counts as gone). */
typedef struct {
    pid_t pid;
    int fd;
    size_t len;
    long long end;
    int killed;                 /* SIGKILL sent; pid stays until it is reaped */
    char out[2048];
} net_probe_t;
int net_probe_start(net_probe_t *p);
int net_probe_fd(const net_probe_t *p);
int net_probe_wait_ms(const net_probe_t *p);
int net_probe_step(net_probe_t *p, const net_link_t *link);
/* A probe past its bound is killed and step answers 0 at once; the process is collected without waiting (it may be
 * stuck in the kernel), so pid stays positive until then. net_probe_kill signals one still running (nothing to do for
 * none); net_probe_reap collects it for at most ms: 1 collected or none, 0 still there. */
void net_probe_kill(net_probe_t *p);
int net_probe_reap(net_probe_t *p, int ms);
/* `network down --holder=`: takes the link down only while link's holder still holds it, checked by the network
 * program under its own lock, so a link someone brought up since is left alone. 1 taken down, 0 left (another
 * link or none), -1 no holder known or the program failed. */
int net_ask_release(const net_link_t *link);
/* its bound: `down` waits up to a teardown grace for the state lock (stopped there, it changes nothing); past it, a
 * `down` that has the lock gets the holder's teardown grace and one more for its own cleanup (daemons, interface,
 * state), so it is not killed halfway */
#define NET_RELEASE_MS (3 * TG_NETWORK_STOP_WAIT_MS)
/* the value of key in key=value lines (the first wins): 1, or 0 when missing */
int conf_value(const char *text, const char *key, char *out, size_t n);

#endif
