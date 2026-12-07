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
        if (!strncmp(line, "mod ", 4)) {
            /* mod <glyph|glyph> <status, | for a new line> or "-" for none */
            char glyphs[64], decl[TG_HOME_PILLS][16];
            int nd = 0, off = 0;
            if (sscanf(line + 4, "%63s %n", glyphs, &off) < 1) continue;
            for (char *s = NULL, *t = strtok_r(glyphs, "|", &s); t && nd < TG_HOME_PILLS; t = strtok_r(NULL, "|", &s))
                snprintf(decl[nd++], 16, "%s", t);
            char *text = line + 4 + off;
            tg_status status;
            for (char *c = text; *c; c++)
                if (*c == '|') *c = '\n';
            if (strcmp(text, "-")) tg_status_parse(text, &status);
            badge_add(&st, (const char (*)[16])decl, nd, strcmp(text, "-") ? &status : NULL);
            printf("pills=%d\n", st.n);
        } else if (!strncmp(line, "alive ", 6)) {
            /* alive <status, | for a new line> <tab> <stat text> */
            char *tab = strchr(line + 6, '\t');
            if (!tab) continue;
            *tab = 0;
            for (char *c = line + 6; *c; c++)
                if (*c == '|') *c = '\n';
            tg_status status;
            tg_status_parse(line + 6, &status);
            printf("alive=%d\n", tg_status_alive(&status, strcmp(tab + 1, "absent") ? tab + 1 : NULL));
        } else if (!strncmp(line, "show ", 5)) {
            show = badge_show_of(line + 5);
        } else if (!strcmp(line, "slots")) {
            int x[TG_STATUS_BADGE_MAX];
            badge_slots(show, &st, W, x);
            printf("slots");
            for (int i = 0; i < st.n; i++) printf(" %d:%d:%d:%d", x[i], st.p[i].glyph, st.p[i].tone, st.p[i].count);
            printf("\n");
        } else if (!strcmp(line, "render")) {
            badge_render(px, W, H, show, &st);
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
            if (sscanf(line + 6, "%d %d", &lease, &busy) == 2) printf("shown=%d\n", badge_shown(show, &st, lease, busy));
        }
        fflush(stdout);
    }
    return 0;
}
