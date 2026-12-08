/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <stdio.h>
#include <string.h>

#include "badge.h"

#define W 260
#define H 40

static badge_state st;
static badge_show show = BADGE_SHOW_ALL;
static uint32_t px[W * H];

static const char *glyph_name(int icon) {
    static const char *const names[] = TG_HOME_GLYPHS;
    for (size_t i = 0; i < TG_HOME_GLYPHS_COUNT; i++) if (tg_ui_icon_named(names[i]) == icon) return names[i];
    return "dot";
}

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
            badge_add(&st, (const char (*)[16])decl, nd, strcmp(text, "-") ? &status : NULL, show);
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
            for (int i = 0; i < st.n; i++) printf(" %d:%s:%d:%d", x[i], glyph_name(st.p[i].glyph), st.p[i].tone, st.p[i].count);
            printf("\n");
        } else if (!strcmp(line, "render")) {
            badge_render(px, W, H, show, &st);
            printf("rendered\n");
        } else if (!strncmp(line, "px ", 3)) {
            int x, y;
            if (sscanf(line + 3, "%d %d", &x, &y) == 2) printf("%08x\n", px[y * W + x]);
        } else if (!strncmp(line, "schema ", 7) || !strncmp(line, "declared ", 9)) {
            /* declared <dir> <schema>: the badge from those mods' status files in dir, as core.display reads them */
            int declared = line[0] == 'd';
            char *dir = line + 9, *text = declared ? strchr(dir, ' ') : line + 7;
            if (!text) continue;
            if (declared) *text++ = 0;
            for (char *c = text; *c; c++) if (*c == ';') *c = '\n';
            badge_decl d[BADGE_SOURCES_MAX];
            int nd = badge_declarations(text, d);
            for (int i = 0; i < nd && !declared; i++) printf("%s:%s:%s\n", d[i].id, d[i].file, d[i].glyph[0]);
            for (int i = 0; i < nd && declared; i++) {
                char p[4608];
                struct stat file = {0};
                tg_status status;
                snprintf(p, sizeof p, "%s/%s", dir, d[i].file);
                int live = tg_status_load(p, &file, &status) >= 0 && tg_status_writer_alive(&status);
                badge_add(&st, (const char (*)[16])d[i].glyph, d[i].n, live ? &status : NULL, show);
            }
        } else if (!strncmp(line, "load ", 5)) {
            static struct stat last;
            static tg_status status;
            int changed = tg_status_load(line + 5, &last, &status);
            printf("load=%d:%s\n", changed, changed < 0 ? "" : status.value);
        } else if (!strcmp(line, "sync")) {
            static badge_state last;
            badge_state next = badge_visible(&st, show, W, 0);
            printf("changed=%d\n", !badge_same(&last, &next));
            last = next;
            st.n = 0;
        } else if (!strncmp(line, "shown ", 6)) {
            int lease, busy;
            if (sscanf(line + 6, "%d %d", &lease, &busy) == 2)
                printf("shown=%d\n", badge_visible(&st, show, W, lease || busy).n != 0);
        }
        fflush(stdout);
    }
    return 0;
}
