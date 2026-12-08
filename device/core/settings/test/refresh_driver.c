/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define main settings_main
#include "../settings.c"
#undef main

/* Let a host test replace the real files between refreshes, without racing a redraw timer. */
int main(int argc, char **argv) {
    if (argc != 2) return 1;
    snprintf(g_sources[0].path, sizeof g_sources[0].path, "%s", argv[1]);
    g_sources[0].label = "Tinkerglass";
    g_nsources = 1;
    console_t c = { .content = 1, .tab = TAB_LOGS, .page = -1 };
    frame_t f = {0};
    char cmd[64];
    while (fgets(cmd, sizeof cmd, stdin)) {
        if (!strcmp(cmd, "down\n")) handle_key(NULL, &c, &f, TG_UI_DOWN);
        if (!strcmp(cmd, "mod\n") && g_ncomp) { strcpy(g_filter, g_comp[0]); g_view_dirty = 1; }
        int changed = refresh_logs();
        f.n = 0;
        g_strn = 0;
        build_logs(&f);
        restore_selection(&c, &f);
        printf("%d\t%s\t%s\n", changed, *g_filter ? g_filter : "*", f.it[c.sel[TAB_LOGS]].label);
        fflush(stdout);
    }
    return 0;
}
