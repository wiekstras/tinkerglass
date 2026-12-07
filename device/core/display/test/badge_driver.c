/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <stdio.h>
#include <string.h>

#include "badge.h"

#define W 260
#define H 40

static badge_state st;
static badge_show show = BADGE_SHOW_ALL;
static uint32_t px[W * H];

int main(void) {
    char line[4096];
    memset(&st, 0, sizeof st);
    while (fgets(line, sizeof line, stdin)) {
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (!strncmp(line, "state ", 6)) {
            char state[16], mode[16], ifname[16];
            long pid;
            unsigned long long start;
            char text[128];
            if (sscanf(line + 6, "%15s %15s %ld %llu %15s", state, mode, &pid, &start, ifname) == 5) {
                snprintf(text, sizeof text, "state=%s\nmode=%s\npid=%ld\nstart=%llu\ninterface=%s\n",
                         state, mode, pid, start, ifname);
                badge_parse_state(text, &st);
                printf("net=%d ap=%d\n", (int)st.net, st.ap);
            }
        } else if (!strncmp(line, "configured ", 11)) {
            st.ap = !strcmp(line + 11, "ap");
        } else if (!strncmp(line, "failed ", 7)) {
            st.failed = atoi(line + 7);
        } else if (!strncmp(line, "show ", 5)) {
            show = badge_show_of(line + 5);
        } else if (!strncmp(line, "viewers ", 8)) {
            const char *v = line + 8;
            if (!strcmp(v, "absent")) {
                st.cast_on = 0;
                st.viewers = 0;
            } else {
                badge_parse_viewers(v, &st);
            }
            printf("cast=%d viewers=%d\n", st.cast_on, st.viewers);
        } else if (!strncmp(line, "wireless ", 9)) {
            int ok = badge_parse_wireless(line + 9, st.ifname, &st);
            printf("rssi=%d %d\n", ok, st.rssi_dbm);
        } else if (!strncmp(line, "arp ", 4)) {
            for (char *c = line + 4; *c; c++)
                if (*c == '|') *c = '\n';
            st.clients = badge_parse_arp(line + 4, st.ifname);
            printf("clients=%d\n", st.clients);
        } else if (!strncmp(line, "bridge ", 7)) {
            long pid = atol(line + 7);
            badge_resolve_bridge(&st, strcmp(line + 7, "absent") ? line + 7 : NULL, pid);
            printf("cast=%d viewers=%d\n", st.cast_on, st.viewers);
        } else if (!strcmp(line, "slots")) {
            int x[BADGE_SLOTS];
            badge_slots(show, &st, -70, W, x);
            printf("slots %d %d %d tones %d %d %d counts %d %d %d\n", x[0], x[1], x[2],
                   badge_tone(BADGE_NET, &st, -70), badge_tone(BADGE_CAST, &st, -70), badge_tone(BADGE_DEV, &st, -70),
                   badge_count(BADGE_NET, &st), badge_count(BADGE_CAST, &st), badge_count(BADGE_DEV, &st));
        } else if (!strncmp(line, "stat ", 5)) {
            badge_resolve_holder(&st, line + 5);
            printf("net=%d\n", (int)st.net);
        } else if (!strcmp(line, "render")) {
            badge_render(px, W, H, show, &st, -70);
            printf("rendered\n");
        } else if (!strncmp(line, "px ", 3)) {
            int x, y;
            if (sscanf(line + 3, "%d %d", &x, &y) == 2) printf("%08x\n", px[y * W + x]);
        } else if (!strcmp(line, "ppm")) {
            printf("P6 %d %d\n", W, H);
            for (int i = 0; i < W * H; i++) {
                uint32_t c = px[i];
                unsigned a = c >> 24, bg = 0x40;
                unsigned r = ((c >> 16) & 255) + bg * (255 - a) / 255, g = ((c >> 8) & 255) + bg * (255 - a) / 255,
                         b = (c & 255) + bg * (255 - a) / 255;
                printf("%02x%02x%02x", r, g, b);
            }
            printf("\n");
        } else if (!strncmp(line, "shown ", 6)) {
            int lease, busy;
            if (sscanf(line + 6, "%d %d", &lease, &busy) == 2) printf("shown=%d\n", badge_shown(show, &st, -70, lease, busy));
        }
        fflush(stdout);
    }
    return 0;
}
