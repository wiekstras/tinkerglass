// SPDX-License-Identifier: AGPL-3.0-or-later
/* More -> Network: what the goggles' network is doing, live, and a row that brings it up or takes it down.
 * Up and down run the network program as its own process, so the holder it leaves behind does not inherit
 * this program's hold on the screen. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../src/net_internal.h"
#include "tg_contract.h"
#include "tg_ui.h"

#define REFRESH_MS 1500
#define ROWS 24

static char g_text[ROWS][2][320];
static tg_ui_item g_items[ROWS];
static int g_n;

static void row(int kind, const char *label, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void row(int kind, const char *label, const char *fmt, ...) {
    if (g_n >= ROWS) return;
    snprintf(g_text[g_n][0], sizeof g_text[g_n][0], "%s", label);
    g_text[g_n][1][0] = 0;
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(g_text[g_n][1], sizeof g_text[g_n][1], fmt, ap);
        va_end(ap);
    }
    g_items[g_n] = (tg_ui_item){ .label = g_text[g_n][0], .detail = g_text[g_n][1][0] ? g_text[g_n][1] : NULL, .kind = kind };
    g_n++;
}

static const char *mode_words(const char *mode) {
    return !strcmp(mode, "ap") ? "Hotspot (the goggles host the network)" : !strcmp(mode, "join") ? "Joined a Wi-Fi network" : mode;
}

static void build(const net_summary_t *m) {
    g_n = 0;
    int up = !strcmp(m->state, "up");
    const char *cfg_mode = mode_name(m->cfg.mode);
    if (up) row(TG_ITEM_LINK, "Turn the network off", "Screen Cast loses its link");
    else if (m->cfg.mode == NET_OFF) row(TG_ITEM_TEXT, "Network is off", "Set Mode to ap (hotspot) or join in Settings, Network");
    else row(TG_ITEM_LINK, "Turn the network on", "Mode %s: %s", cfg_mode, m->cfg.mode == NET_AP ? "host a hotspot" : "join a Wi-Fi network");

    if (up) {
        row(TG_ITEM_TEXT, "Status", "Up since %ld s: %s", (long)(time(NULL) - m->since), mode_words(m->mode));
        row(TG_ITEM_TEXT, "Network name", "%s", m->ssid);
        row(TG_ITEM_TEXT, "Goggles' address", "%s%s", *m->address ? m->address : "none yet",
            !strcmp(m->mode, "ap") ? "  (Screen Cast on a phone: this address)" : "");
        if (m->sig.freq_mhz > 0)
            row(TG_ITEM_TEXT, "Radio", "%s GHz, channel %d (%d MHz), band setting %s", m->sig.band, m->sig.channel, m->sig.freq_mhz, band_name(m->band));
        if (!strcmp(m->mode, "join")) {
            if (m->sig.have_rssi) row(TG_ITEM_TEXT, "Signal", "%d dBm, %d Mbit/s", m->sig.rssi, m->sig.link_mbps);
            else row(TG_ITEM_TEXT, "Signal", "no reading");
        } else {
            if (!m->nclients) row(TG_ITEM_TEXT, "Connected devices", "none yet: join \"%s\" on the phone", m->ssid);
            for (int i = 0; i < m->nclients; i++) row(TG_ITEM_TEXT, i ? "" : "Connected devices", "%s", m->clients[i]);
        }
    } else {
        row(TG_ITEM_TEXT, "Status", "%s", !strcmp(m->state, "down") ? "Not connected" : m->state);
        if (*m->last_error) row(TG_ITEM_TEXT, "Last attempt failed", "%s", m->last_error);
    }
    if (*m->problem) row(TG_ITEM_TEXT, "Settings problem", "%s", m->problem);

    row(TG_ITEM_TEXT, "Screen Cast", "%s", m->screencast ? (up ? "running, streams over this network" : "running, but the network is not up") : "not running");
    if (m->cfg.mode == NET_AP)
        row(TG_ITEM_TEXT, "Hotspot settings in use", "%s, %s%s", m->cfg.channel > 14 ? "5 GHz" : "2.4 GHz",
            *m->cfg.country ? "country " : "no country", m->cfg.country);
    else if (m->cfg.mode == NET_JOIN)
        row(TG_ITEM_TEXT, "Join settings in use", "network \"%s\", band %s (channel_5g and country only apply to the hotspot)", m->cfg.ssid, band_name(m->cfg.band));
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

int net_page(void) {
    tg_ui *ui = tg_ui_open_popup("network");
    if (!ui) return 1;
    int sel = 0;
    for (;;) {
        net_summary_t m;
        net_summary(&m);
        build(&m);
        if (sel >= g_n) sel = 0;
        tg_ui_list(ui, "Network", "Live, refreshed every 1.5 s", g_items, g_n, sel, "OK: turn on or off   Back: close");
        tg_ui_present(ui);
        int k = tg_ui_key(ui, REFRESH_MS);
        if (k == TG_UI_EXIT || k == TG_UI_BACK) break;
        if (k == TG_UI_UP) sel = (sel + g_n - 1) % g_n;
        else if (k == TG_UI_DOWN) sel = (sel + 1) % g_n;
        else if (k == TG_UI_OK && sel == 0 && g_items[0].kind == TG_ITEM_LINK) {
            int up = !strcmp(m.state, "up");
            tg_ui_message(ui, up ? "Turning the network off" : "Turning the network on", up ? "" : "Up to a minute for a joined network");
            tg_ui_present(ui);
            network(up ? "down" : "up");
        }
    }
    tg_ui_close(ui);
    return 0;
}
