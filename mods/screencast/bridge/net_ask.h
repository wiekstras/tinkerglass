// SPDX-License-Identifier: AGPL-3.0-or-later
/* Screen Cast asks the network mod for a link: it runs mods/network/bin/network (mods/network/README.md) and
 * reads its stdout. */
#ifndef TG_SCREENCAST_NET_ASK_H
#define TG_SCREENCAST_NET_ASK_H

#include <arpa/inet.h>
#include <net/if.h>
#include <signal.h>
#include <stddef.h>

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
/* `network up`: 0 with *link, or -1 with the reason in err. While *stop is set the program is told to stop
 * (it undoes what it started) and -1 comes back. */
int net_ask_up(const volatile sig_atomic_t *stop, net_link_t *link, char *err, size_t n);
/* `network signal --peer ip`: the JSON object in out, 0 or the exit status; at most 1.5 s */
int net_ask_signal(const char *peer, char *out, size_t n);
/* `network down --holder=`: takes the link down only while link's holder still holds it, checked by the network
 * program under its own lock, so a link someone brought up since is left alone. 1 taken down, 0 left (another
 * link or none), -1 no holder known or the program failed. */
int net_ask_release(const net_link_t *link);
/* plain `network down`, whoever holds the link: only for the user's own "stop Screen Cast and network" */
void net_ask_down(void);
/* opens the goggles' Network page (`network page`) on its own, so the user sees why the link is not up */
void net_ask_page(void);
int net_link_now(net_link_t *link);

#endif
