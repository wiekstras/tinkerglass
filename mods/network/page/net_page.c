// SPDX-License-Identifier: AGPL-3.0-or-later
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../src/net_internal.h"
#include "tg_contract.h"
#include "tg_ui.h"
#include "tgc.h"

#define REFRESH_MS 1500
#define ROWS 28

static char g_text[ROWS][3][320];
static tg_ui_item g_items[ROWS];
static int g_n;

static tg_ui_item *row(int kind, const char *label, const char *value, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static tg_ui_item *row(int kind, const char *label, const char *value, const char *fmt, ...) {
    static tg_ui_item spare;
    if (g_n >= ROWS) return &spare;
    snprintf(g_text[g_n][0], sizeof g_text[g_n][0], "%s", label);
    snprintf(g_text[g_n][2], sizeof g_text[g_n][2], "%s", value ? value : "");
    g_text[g_n][1][0] = 0;
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(g_text[g_n][1], sizeof g_text[g_n][1], fmt, ap);
        va_end(ap);
    }
    g_items[g_n] = (tg_ui_item){ .label = g_text[g_n][0], .detail = g_text[g_n][1][0] ? g_text[g_n][1] : NULL,
                                 .value = value ? g_text[g_n][2] : NULL, .kind = kind };
    return &g_items[g_n++];
}

static int viewers(void) {
    char p[NET_PATH_MAX];
    snprintf(p, sizeof p, "%s/screencast/viewers", TG_PATH_RUN);
    FILE *f = fopen(p, "re");
    int n = -1;
    if (f) { if (fscanf(f, "%d", &n) != 1) n = -1; fclose(f); }
    return n;
}

static void cast_where(char *out, size_t n) {
    char p[NET_PATH_MAX];
    snprintf(p, sizeof p, "%s/screencast/net", TG_PATH_RUN);
    if (sys_read(p, out, n) <= 0) out[0] = 0;
    out[strcspn(out, "\n")] = 0;
}

static const char *const MODES[] = { "off", "ap", "join" };
static const char *const MODE_NAMES[] = { "Off", "Hotspot", "Join a network" };

enum { DO_NONE, DO_WIFI, DO_MODE };
static int g_do[ROWS];

static void build(const net_summary_t *m) {
    g_n = 0;
    int up = !strcmp(m->state, "up"), ap = !strcmp(m->mode, "ap");
    int busy = !strcmp(m->state, "starting") || !strcmp(m->state, "stopping");
    tg_ui_item *it;
    row(TG_ITEM_HEADER, "STATUS", NULL, NULL);
    if (up) {
        it = row(TG_ITEM_TEXT, "Wi-Fi", "", "%s", *m->address ? m->address : "no address yet");
        snprintf(g_text[g_n - 1][2], sizeof g_text[0][2], "%s %s", ap ? "Hosting" : "Joined", m->ssid);
        it->dot = TG_UI_DOT_GREEN;
        if (!ap && m->sig.have_rssi && m->sig.rssi < TG_STATUS_BADGE_WEAK_DBM) it->dot = TG_UI_DOT_AMBER;
    } else if (busy) {
        it = row(TG_ITEM_TEXT, "Wi-Fi", m->state[2] == 'a' ? (m->mode[0] == 'a' ? "Starting hotspot…" : "Connecting…") : "Turning off…", NULL);
        it->dot = TG_UI_DOT_AMBER;
    } else if (m->cfg.mode != NET_OFF && *m->last_error) {
        it = row(TG_ITEM_TEXT, "Wi-Fi", "Failed", "%s", m->last_error);
        it->dot = TG_UI_DOT_RED;
    } else {
        it = row(TG_ITEM_TEXT, "Wi-Fi", "Off", NULL);
        it->dot = TG_UI_DOT_GREY;
    }
    char where[80];
    int nv = m->screencast ? viewers() : -1;
    if (m->screencast) cast_where(where, sizeof where);
    if (!m->screencast) it = row(TG_ITEM_TEXT, "Screen Cast", "Off", "Switch it in Tinkerglass");
    else if (nv >= 0) it = row(TG_ITEM_TEXT, "Screen Cast", "", "%s", *where ? where : "starting");
    else it = row(TG_ITEM_TEXT, "Screen Cast", "On", "%s", *where ? where : "starting");
    if (m->screencast && nv >= 0) snprintf(g_text[g_n - 1][2], sizeof g_text[0][2], "%d watching", nv);
    it->dot = !m->screencast ? TG_UI_DOT_GREY : nv > 0 ? TG_UI_DOT_GREEN : TG_UI_DOT_BLUE;

    row(TG_ITEM_HEADER, "CONTROLS", NULL, NULL);
    if (m->cfg.mode == NET_OFF && !up && !busy) {
        row(TG_ITEM_TEXT, "Wi-Fi switch", "unavailable", "Choose a mode below first");
    } else if (busy) {
        row(TG_ITEM_TEXT, "Wi-Fi switch", "wait", "%s", m->state);
    } else {
        g_do[g_n] = DO_WIFI;
        row(TG_ITEM_TOGGLE, "Wi-Fi", up ? "1" : "0", "%s", m->cfg.mode == NET_AP ? "Hotspot" : "Join");
        if (m->cfg.mode != NET_OFF && m->cfg.ssid[0])
            snprintf(g_text[g_n - 1][1], sizeof g_text[0][1], "%s \"%s\"", m->cfg.mode == NET_AP ? "Hotspot" : "Join", m->cfg.ssid);
    }
    g_do[g_n] = DO_MODE;
    row(TG_ITEM_PICKER, "Mode", MODE_NAMES[m->cfg.mode], "Applies at once");
    if (*m->problem) row(TG_ITEM_TEXT, "Settings problem", NULL, "%s", m->problem);

    if (up) {
        row(TG_ITEM_HEADER, "DETAILS", NULL, NULL);
        char v[64];
        if (ap) {
            snprintf(v, sizeof v, "%d", m->nclients);
            row(TG_ITEM_TEXT, "Devices on hotspot", v, NULL);
            for (int i = 0; i < m->nclients; i++) row(TG_ITEM_TEXT, "", m->clients[i], NULL);
        } else if (m->sig.have_rssi) {
            snprintf(v, sizeof v, "%d dBm", m->sig.rssi);
            row(TG_ITEM_TEXT, "Signal", v, "%d Mbit/s", m->sig.link_mbps);
        }
        if (m->sig.freq_mhz > 0) {
            snprintf(v, sizeof v, "%s GHz, channel %d", m->sig.band, m->sig.channel);
            row(TG_ITEM_TEXT, "Radio", v, NULL);
        }
        snprintf(v, sizeof v, "%ld s", (long)(time(NULL) - m->since));
        row(TG_ITEM_TEXT, "Up for", v, NULL);
    }
    row(TG_ITEM_TEXT, "Name, password, band, channels", NULL, "Tinkerglass  ›  Mod settings  ›  Network, or the PC app");
    for (int i = 0; i < g_n; i++) if (!tg_ui_selectable(&g_items[i])) g_do[i] = DO_NONE;
}

/* by its own path, not /proc/self/exe: the holder it leaves is found by its process name, which exec takes from
 * the path */
static int network(const char *arg) {
    char self[NET_PATH_MAX];
    ssize_t len = readlink("/proc/self/exe", self, sizeof self - 1);
    if (len <= 0) return -1;
    self[len] = 0;
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        for (int fd = 3; fd < 1024; fd++) close(fd);
        int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); }
        execl(self, TG_NETWORK_MOD, arg, (char *)NULL);
        _exit(127);
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0) {}
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int page_take(void) {
    char p[NET_PATH_MAX];
    sys_run_path(p, sizeof p, NET_PAGE_LOCK_FILE);
    int fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    for (int i = 0; i < 60; i++) {
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
            char b[24];
            int len = snprintf(b, sizeof b, "%d\n", (int)getpid());
            if (ftruncate(fd, 0) < 0 || pwrite(fd, b, (size_t)len, 0) < 0) {}
            return fd;
        }
        if (i == 0 || i == 40) {
            char b[24] = "";
            ssize_t got = pread(fd, b, sizeof b - 1, 0);
            pid_t old = got > 0 ? (pid_t)atoi(b) : 0;
            char comm[32] = "", cp[48];
            snprintf(cp, sizeof cp, "/proc/%d/comm", (int)old);
            if (old > 0 && old != getpid() && sys_read(cp, comm, sizeof comm) > 0 && !strncmp(comm, TG_NETWORK_MOD "\n", sizeof TG_NETWORK_MOD))
                kill(old, i ? SIGKILL : SIGTERM);
        }
        usleep(50000);
    }
    close(fd);
    return -1;
}

int net_page(void) {
    int lock = page_take();
    if (lock < 0) return 1;
    tg_ui *ui = tg_ui_open_popup("network");
    if (!ui) {
        close(lock);
        return 1;
    }
    int sel = -1;
    for (;;) {
        net_summary_t m;
        net_summary(&m);
        build(&m);
        sel = tg_ui_move(g_items, g_n, sel, 0);
        tg_ui_list(ui, "Wi-Fi", NULL, g_items, g_n, sel, "Back  close");
        tg_ui_present(ui);
        int k = tg_ui_key(ui, REFRESH_MS);
        if (k == TG_UI_EXIT || k == TG_UI_BACK) break;
        if (k == TG_UI_UP || k == TG_UI_DOWN) {
            int to = tg_ui_move(g_items, g_n, sel, k == TG_UI_UP ? -1 : 1);
            if (to >= 0) sel = to;
        } else if (k == TG_UI_OK && sel >= 0 && g_do[sel] == DO_WIFI) {
            int up = !strcmp(m.state, "up");
            tg_ui_message(ui, up ? "Turning Wi-Fi off…" : "Turning Wi-Fi on…", NULL);
            tg_ui_present(ui);
            network(up ? "down" : "up");
        } else if (k == TG_UI_OK && sel >= 0 && g_do[sel] == DO_MODE) {
            int to = tg_ui_pick(ui, "Mode", MODE_NAMES, 3, m.cfg.mode);
            if (to == -2) break;
            if (to >= 0 && to != (int)m.cfg.mode) {
                const char *key = "mode";
                if (tgc_cfg_set(TG_NETWORK_MOD, 1, &key, &MODES[to], NULL, NULL, 0) < 0)
                    tgc_log('E', "network", "cannot save the mode: %s", strerror(errno));
            }
        }
    }
    tg_ui_close(ui);
    close(lock);
    return 0;
}
