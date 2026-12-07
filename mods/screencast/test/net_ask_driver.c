// SPDX-License-Identifier: AGPL-3.0-or-later
#include <stdio.h>
#include <string.h>

#include "cast_config.h"
#include "net_ask.h"

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    if (!strcmp(argv[1], "config")) {
        cast_cfg_t c;
        cast_config(&c);
        printf("port=%d discovery=%d dport=%d leave=%d\n", c.port, c.discovery, c.discovery_port, (int)c.leave);
    } else if (!strcmp(argv[1], "wanted")) {
        printf("wanted=%d\n", net_wanted());
    } else if (!strcmp(argv[1], "up")) {
        net_link_t l;
        char err[300];
        int rc = net_ask_up(NULL, &l, err, sizeof err);
        if (rc) printf("rc=%d err=%s\n", rc, err);
        else printf("rc=0 link=%s mode=%s if=%s ip=%s changed=%d holder=%s\n", l.link, l.mode, l.ifname, l.ip, l.changed, l.holder);
    } else if (!strcmp(argv[1], "release") && argc == 3) {
        net_link_t l = { .changed = 1 };
        snprintf(l.holder, sizeof l.holder, "%s", argv[2]);
        printf("release=%d\n", net_ask_release(&l));
    } else if (!strcmp(argv[1], "down")) {
        net_ask_down();
        printf("down\n");
    } else if (!strcmp(argv[1], "signal")) {
        char out[1024];
        int rc = net_ask_signal(argc > 2 ? argv[2] : NULL, out, sizeof out);
        printf("rc=%d %s", rc, out);
    } else if (!strcmp(argv[1], "now")) {
        net_link_t l;
        if (net_link_now(&l)) printf("now=1 link=%s mode=%s if=%s ip=%s changed=%d holder=%s\n", l.link, l.mode, l.ifname, l.ip, l.changed, l.holder);
        else printf("now=0\n");
    } else return 2;
    return 0;
}
