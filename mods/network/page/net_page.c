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
#define MAX_ROWS 64

static char g_text[192][192];
static int g_textn;

static const char *tf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static const char *tf(const char *fmt, ...) {
    char *b = g_text[g_textn++ % 192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, 192, fmt, ap);
    va_end(ap);
    return b;
}

enum { DO_NONE, DO_WIFI, DO_MODE };

typedef struct { tg_ui_item it[MAX_ROWS]; int do_[MAX_ROWS]; int n; } frame_t;

static void add(frame_t *f, int do_, tg_ui_item it) {
    if (f->n >= MAX_ROWS) return;
    f->it[f->n] = it;
    f->do_[f->n] = do_;
    f->n++;
}

static int viewers(void) {
    char p[TGC_PATH_MAX];
    tgc_join(p, sizeof p, TG_PATH_RUN, "screencast/viewers");
    FILE *f = fopen(p, "re");
    int n = -1;
    if (f) { if (fscanf(f, "%d", &n) != 1) n = -1; fclose(f); }
    return n;
}

static void cast_where(char *out, size_t n) {
    char p[TGC_PATH_MAX];
    tgc_join(p, sizeof p, TG_PATH_RUN, "screencast/net");
    if (tgc_read(p, out, n) < 0) out[0] = 0;
    out[strcspn(out, "\n")] = 0;
}

static const char *const MODES[] = { "off", "ap", "join" };
static const char *const MODE_NAMES[] = { "Off", "Hotspot", "Join a network" };

static const char *const SOURCE_LABEL[] = { "Off", "Hotspot", "Join" };

enum { TAB_CONNECTION, TAB_RADIO, TAB_DEVICES, NTABS };

static const char *g_note;

static int sig_bars(const net_summary_t *m) {
    if (!m->sig.have_rssi) return 0;
    return m->sig.rssi >= -55 ? 4 : m->sig.rssi >= -65 ? 3 : m->sig.rssi >= -75 ? 2 : 1;
}

static const char *status_label(const net_summary_t *m, int up, int ap) {
    if (!up) return NULL;
    if (ap) return "AP";
    if (m->sig.have_rssi && m->sig.rssi < TG_STATUS_BADGE_WEAK_DBM) return "WEAK";
    return "JOIN";
}

static void status_tile(frame_t *f, const net_summary_t *m) {
    int up = !strcmp(m->state, "up"), ap = !strcmp(m->mode, "ap");
    int busy = !strcmp(m->state, "starting") || !strcmp(m->state, "stopping");
    uint32_t dot;
    const char *value, *detail;
    if (up) {
        dot = TG_UI_DOT_GREEN;
        value = ap ? m->ssid : tf("Joined %s", m->ssid);
        if (ap) {
            detail = tf("%s  ·  %d device%s", *m->address ? m->address : "no address yet",
                        m->nclients, m->nclients == 1 ? "" : "s");
        } else if (m->sig.have_rssi) {
            detail = tf("%s  ·  %s GHz  ·  %d dBm", *m->address ? m->address : "no address yet",
                        *m->sig.band ? m->sig.band : "?", m->sig.rssi);
            dot = m->sig.rssi < TG_STATUS_BADGE_WEAK_DBM ? TG_UI_DOT_AMBER : dot;
        } else {
            detail = tf("%s%s%s", *m->address ? m->address : "no address yet",
                        m->band != BAND_AUTO ? "  ·  " : "", m->band != BAND_AUTO ? band_text(m->band) : "");
        }
    } else if (busy) {
        dot = TG_UI_DOT_AMBER;
        value = m->state[2] == 'a' ? (m->mode[0] == 'a' ? "Starting hotspot…" : "Connecting…") : "Turning off…";
        detail = "";
    } else if (m->cfg.mode != NET_OFF && *m->last_error) {
        dot = TG_UI_DOT_RED;
        value = "Failed";
        detail = m->last_error;
    } else {
        dot = TG_UI_DOT_GREY;
        value = "Off";
        detail = m->cfg.mode == NET_OFF ? "Mode is off" : "Not up";
    }
    add(f, DO_NONE, (tg_ui_item){ .label = "Wi-Fi", .value = value, .detail = detail, .kind = TG_ITEM_TILE,
                                 .dot = dot, .tag = status_label(m, up, ap),
                                 .icon = up ? (ap ? TG_ICON_ROUTER : TG_ICON_SIGNAL)
                                       : m->cfg.mode != NET_OFF && *m->last_error ? TG_ICON_FAULT : TG_ICON_SIGNAL,
                                 .level = !ap ? sig_bars(m) : -1 });
}

static void build_connection(frame_t *f, const net_summary_t *m) {
    int up = !strcmp(m->state, "up");
    int busy = !strcmp(m->state, "starting") || !strcmp(m->state, "stopping");
    add(f, DO_NONE, (tg_ui_item){ .label = "CONTROLS", .kind = TG_ITEM_HEADER });
    if (m->cfg.mode == NET_OFF && !up && !busy) {
        add(f, DO_NONE, (tg_ui_item){ .label = "Wi-Fi switch", .value = "unavailable",
                                     .detail = "Choose a mode first", .kind = TG_ITEM_TEXT });
    } else if (busy) {
        add(f, DO_NONE, (tg_ui_item){ .label = "Wi-Fi switch", .value = "wait", .detail = m->state,
                                     .kind = TG_ITEM_TEXT });
    } else {
        add(f, DO_WIFI, (tg_ui_item){ .label = "Wi-Fi", .kind = TG_ITEM_TOGGLE, .value = up ? "1" : "0",
                                     .detail = tf("%s%s", m->cfg.mode == NET_AP ? "Hotspot" : "Join",
                                                  m->cfg.ssid[0] ? tf(" \"%.24s\"", m->cfg.ssid) : "") });
    }
    add(f, DO_MODE, (tg_ui_item){ .label = "Mode", .value = MODE_NAMES[m->cfg.mode], .kind = TG_ITEM_PICKER,
                                 .detail = "Applies at once" });
    if (*m->problem)
        add(f, DO_NONE, (tg_ui_item){ .label = "Problem", .detail = m->problem, .kind = TG_ITEM_TEXT });
    add(f, DO_NONE, (tg_ui_item){ .label = "Name, password, band and channels live in Settings",
                                 .detail = "Tinkerglass  ›  Settings  ›  Network, or the PC app",
                                 .kind = TG_ITEM_TEXT });
}

static void build_radio(frame_t *f, const net_summary_t *m) {
    int up = !strcmp(m->state, "up"), ap = !strcmp(m->mode, "ap");
    if (up && m->sig.have_rssi) {
        add(f, DO_NONE, (tg_ui_item){ .label = "Signal", .value = tf("%d dBm", m->sig.rssi),
                                     .detail = tf("%s%s", m->sig.link_mbps > 0 ? tf("%d Mbit/s", m->sig.link_mbps) : "",
                                                  m->sig.freq_mhz > 0 ? tf("  ·  channel %d", m->sig.channel) : ""),
                                     .kind = TG_ITEM_TILE, .icon = TG_ICON_SIGNAL, .level = sig_bars(m),
                                     .dot = m->sig.rssi < TG_STATUS_BADGE_WEAK_DBM ? TG_UI_DOT_AMBER : TG_UI_DOT_GREEN,
                                     .tag = m->sig.rssi < TG_STATUS_BADGE_WEAK_DBM ? "WEAK" : "GOOD" });
    } else {
        add(f, DO_NONE, (tg_ui_item){ .label = "Signal", .value = up ? "not measured" : "no link",
                                     .detail = up ? "Wi-Fi links report strength; the hotspot does not" : "Bring Wi-Fi up first",
                                     .kind = TG_ITEM_TILE, .dot = up ? TG_UI_DOT_BLUE : TG_UI_DOT_GREY });
    }
    add(f, DO_NONE, (tg_ui_item){ .label = "DETAILS", .kind = TG_ITEM_HEADER });
    add(f, DO_NONE, (tg_ui_item){ .label = "Band", .value = band_text(m->band), .kind = TG_ITEM_TEXT });
    add(f, DO_NONE, (tg_ui_item){ .label = "Interface", .value = *m->ifname ? m->ifname : "—", .kind = TG_ITEM_TEXT });
    if (m->sig.freq_mhz > 0)
        add(f, DO_NONE, (tg_ui_item){ .label = "Frequency", .value = tf("%d MHz", m->sig.freq_mhz), .kind = TG_ITEM_TEXT });
    if (up && m->since > 0)
        add(f, DO_NONE, (tg_ui_item){ .label = "Up for", .value = tf("%ld min", (long)(time(NULL) - m->since) / 60),
                                     .kind = TG_ITEM_TEXT });
    add(f, DO_NONE, (tg_ui_item){ .label = "Radio", .value = ap ? "hostapd" : "wpa_supplicant", .kind = TG_ITEM_TEXT });
}

static void build_devices(frame_t *f, const net_summary_t *m) {
    int up = !strcmp(m->state, "up"), ap = !strcmp(m->mode, "ap");
    int nv = m->screencast ? viewers() : -1;
    char where[96] = "";
    if (m->screencast) cast_where(where, sizeof where);
    if (up && ap)
        add(f, DO_NONE, (tg_ui_item){ .label = "Hotspot", .value = tf("%d device%s", m->nclients, m->nclients == 1 ? "" : "s"),
                                     .detail = tf("on %s", *m->address ? m->address : "the hotspot"),
                                     .kind = TG_ITEM_TILE, .dot = m->nclients ? TG_UI_DOT_GREEN : TG_UI_DOT_GREY,
                                     .icon = TG_ICON_PERSON, .tag = "AP" });
    add(f, DO_NONE, (tg_ui_item){ .label = "Screen Cast", .value = !m->screencast ? "Off" :
                                 nv > 0 ? tf("%d watching", nv) : "On, no viewers",
                                 .detail = !m->screencast ? "Switch it in Tinkerglass" :
                                 nv >= 0 && *where ? tf("viewer at %s", where) : "waiting for a viewer",
                                 .kind = TG_ITEM_TILE, .icon = TG_ICON_CAST, .level = nv > 0,
                                 .dot = !m->screencast ? TG_UI_DOT_GREY : nv > 0 ? TG_UI_DOT_GREEN : TG_UI_DOT_BLUE,
                                 .tag = *where ? "LAN" : m->screencast ? "USB" : NULL });
    add(f, DO_NONE, (tg_ui_item){ .label = "HOTSPOT CLIENTS", .kind = TG_ITEM_HEADER });
    if (!up || !ap) {
        add(f, DO_NONE, (tg_ui_item){ .label = "No hotspot running",
                                     .detail = "The goggles join a network instead; clients are the router's",
                                     .kind = TG_ITEM_TEXT });
    } else if (!m->nclients) {
        add(f, DO_NONE, (tg_ui_item){ .label = "No devices yet", .detail = "Phones and PCs appear here as they connect",
                                     .kind = TG_ITEM_TEXT });
    } else {
        for (int i = 0; i < m->nclients; i++)
            add(f, DO_NONE, (tg_ui_item){ .label = m->clients[i], .detail = "connected to the hotspot", .kind = TG_ITEM_TEXT });
    }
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

static void mode_step(tg_ui *ui, const net_summary_t *m, int dir) {
    int to = ((int)m->cfg.mode + dir + 3) % 3;
    if (to == (int)m->cfg.mode) return;
    const char *key = "mode";
    if (tgc_cfg_set(TG_NETWORK_MOD, 1, &key, &MODES[to], NULL, NULL, 0) < 0) {
        tgc_log('E', "network", "cannot save the mode: %s", strerror(errno));
        return;
    }
    int up = !strcmp(m->state, "up");
    if (up) {
        tg_ui_message(ui, tf("Wi-Fi: %s…", MODE_NAMES[to]), "Switching the link");
        tg_ui_present(ui);
        network("down");
    }
    if (to != NET_OFF) {
        tg_ui_message(ui, tf("Wi-Fi: %s…", MODE_NAMES[to]), up ? "Bringing the link up" : NULL);
        tg_ui_present(ui);
        network("up");
    }
    g_note = "Saved";
}

static void live_lines(tg_ui_line *live, int *nl, const net_summary_t *m) {
    int nv = m->screencast ? viewers() : -1;
    *nl = 0;
    const char *w = !strcmp(m->state, "up") ? (m->mode[0] == 'a' ? "Hotspot" : "Joined")
                  : !strcmp(m->state, "starting") ? "Starting" : !strcmp(m->state, "stopping") ? "Stopping"
                  : *m->last_error ? "Failed" : "Off";
    uint32_t wd = !strcmp(m->state, "up") ? TG_UI_DOT_GREEN
                : (!strcmp(m->state, "starting") || !strcmp(m->state, "stopping")) ? TG_UI_DOT_AMBER
                : m->cfg.mode == NET_OFF ? TG_UI_DOT_GREY : *m->last_error ? TG_UI_DOT_RED : TG_UI_DOT_GREY;
    live[(*nl)++] = (tg_ui_line){ .label = "Wi-Fi", .value = w, .dot = wd };
    live[(*nl)++] = (tg_ui_line){ .label = "Cast", .value = !m->screencast ? "Off" : nv > 0 ? tf("%d watching", nv) : "On",
                                 .dot = !m->screencast ? TG_UI_DOT_GREY : nv > 0 ? TG_UI_DOT_GREEN : TG_UI_DOT_BLUE };
}

int net_page(void) {
    int lock = page_take();
    if (lock < 0) return 1;
    tg_ui *ui = tg_ui_open_popup("network");
    if (!ui) {
        close(lock);
        return 1;
    }
    int tab = TAB_CONNECTION, focus = 1;
    int sel[NTABS] = { 0, 0, 0 };
    for (;;) {
        g_textn = 0;
        net_summary_t m;
        net_summary(&m);
        frame_t f = { 0 };
        int nv = m.screencast ? viewers() : -1;
        status_tile(&f, &m);
        switch (tab) {
        case TAB_CONNECTION: build_connection(&f, &m); break;
        case TAB_RADIO: build_radio(&f, &m); break;
        default: build_devices(&f, &m); break;
        }
        int *selp = &sel[tab];
        *selp = tg_ui_move(f.it, f.n, *selp, 0);
        int up = !strcmp(m.state, "up");
        tg_ui_tab tabs[NTABS] = {
            { .label = "Wi-Fi", .icon = TG_ICON_WIFI, .value = SOURCE_LABEL[m.cfg.mode] },
            { .label = "Radio", .icon = TG_ICON_SIGNAL, .value = m.band != BAND_AUTO ? tf("%s GHz", m.band == BAND_24 ? "2.4" : "5") : NULL },
            { .label = "Devices", .icon = TG_ICON_DEVICES,
              .value = !strcmp(m.mode, "ap") && up ? tf("%d", m.nclients) : nv > 0 ? tf("%d", nv) : NULL },
        };
        tg_ui_line live[2];
        int nlive = 0;
        live_lines(live, &nlive, &m);
        tg_ui_head head = { .crumb = "TINKERGLASS" };
        if (tab == TAB_CONNECTION) {
            head.title = "Wi-Fi";
            head.subtitle = m.cfg.mode == NET_OFF ? "Mode is off: Wi-Fi follows the Mode setting" : "On/off and the mode; applies at once";
            head.status = up ? "link up" : "link down";
        } else if (tab == TAB_RADIO) {
            head.title = "Radio";
            head.subtitle = "Where the radio is and how strong the link is";
            head.status = band_text(m.band);
        } else {
            head.title = "Devices";
            head.subtitle = "Who is on your hotspot and who is watching";
        }
        head.note = g_note;
        g_note = NULL;
        tg_ui_screen sc = { .tabs = tabs, .ntabs = NTABS, .tab = tab, .focus = focus, .dim_rail = 0,
                            .head = head, .live = live, .nlive = nlive, .items = f.it, .n = f.n, .sel = *selp,
                            .hint = "UP/DOWN  move   ·   Back  close" };
        tg_ui_pane(ui, &sc);
        tg_ui_present(ui);
        int k = tg_ui_key(ui, REFRESH_MS);
        if (k == TG_UI_EXIT || k == TG_UI_BACK) break;
        if (focus == 0) {
            if (k == TG_UI_UP || k == TG_UI_DOWN) {
                tab = (tab + (k == TG_UI_UP ? -1 : 1) + NTABS) % NTABS;
            } else if (k == TG_UI_RIGHT || k == TG_UI_OK || k == TG_UI_LEFT) {
                focus = 1;
            }
            continue;
        }
        if (k == TG_UI_UP) {
            int first = tg_ui_move(f.it, f.n, 0, 0);
            if (sel[tab] == first) { focus = 0; continue; }
            sel[tab] = tg_ui_move(f.it, f.n, sel[tab], -1);
            continue;
        }
        if (k == TG_UI_DOWN) {
            sel[tab] = tg_ui_move(f.it, f.n, sel[tab], 1);
            continue;
        }
        if (sel[tab] < 0 || sel[tab] >= f.n) continue;
        int do_ = f.do_[sel[tab]];
        if (k == TG_UI_LEFT || k == TG_UI_RIGHT) {
            if (do_ == DO_WIFI) {
                tg_ui_message(ui, up ? "Turning Wi-Fi off…" : "Turning Wi-Fi on…", NULL);
                tg_ui_present(ui);
                network(up ? "down" : "up");
            } else if (do_ == DO_MODE) {
                mode_step(ui, &m, k == TG_UI_LEFT ? -1 : 1);
            }
            continue;
        }
        if (k != TG_UI_OK) continue;
        if (do_ == DO_WIFI) {
            tg_ui_message(ui, up ? "Turning Wi-Fi off…" : "Turning Wi-Fi on…", NULL);
            tg_ui_present(ui);
            network(up ? "down" : "up");
        } else if (do_ == DO_MODE) {
            mode_step(ui, &m, 1);
        }
    }
    tg_ui_close(ui);
    close(lock);
    return 0;
}
