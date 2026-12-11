/*
 * analog_channels.c — Recked Analog Band Search & Channel List UI.
 *
 * Uses tg_ui_open_popup() so the controls float cleanly over DJI's UI / live VIDEO0
 * feed without tearing down video (with list.lock fullscreen fallback if needed).
 * Combines 5.8 GHz band scanning + per-band browsing with Recked's own receiver
 * controls (RF Search-Hold/Slow-DC and TV standard).
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "analog_conf.h"
#include "tg_ui.h"

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SCAN_CMD_TIMEOUT_MS 60000
#define STATUS_WAIT_MS      20000

static char command_error[160];

enum {
    ROW_SEARCH = 0,
    ROW_FILTER,
    ROW_ASSIST,
    ROW_DEMOD,
    ROW_STD_SCOPE,
    ROW_CH_BASE
};

static int64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int view_is_running(void)
{
    char p[280];
    rk_run_dir_path(p, sizeof p, "view.lock");
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    int held = flock(fd, LOCK_SH | LOCK_NB) != 0;
    close(fd);
    return held;
}

static int is_flying_armed(void)
{
    char p[280];
    rk_run_dir_path(p, sizeof p, "flying");
    return access(p, F_OK) == 0;
}

static int send_cmd(const char *line)
{
    const char *step;
    int rc = rk_queue_receiver_command(RK_ANALOG_IPC, line, &step);
    if (rc < 0) rk_command_error(command_error, sizeof command_error, "Receiver command", step, rc);
    return rc;
}

static int show_error(tg_ui *ui, const char *title, const char *message)
{
    tg_ui_message(ui, title, message);
    tg_ui_present(ui);
    tg_ui_key(ui, 2500);
    return -1;
}

static void sync_rf_opts(tg_ui *ui, const rk_conf_t *c)
{
    char cmd[96];
    snprintf(cmd, sizeof cmd, "set-search-hold %d\nset-dc-cal %d\nset-std %s\n",
             c->rf_assist ? 1 : 0, c->rf_assist ? 1 : 0,
             c->std == 2 ? "pal" : (c->std == 1 ? "ntsc" : "auto"));
    if (send_cmd(cmd) < 0) show_error(ui, "Receiver settings", command_error);
}

/* Classic <-> Quadversity Fusion. Saved for the next start; a running receiver switches now and
 * reports the mode it actually runs (Quadversity falls back to Classic on its own). */
static void toggle_demod(tg_ui *ui, rk_conf_t *c)
{
    c->quad = !c->quad;
    (void)rk_conf_save(c);
    if (view_is_running() &&
        send_cmd(c->quad ? "set-demod quadversity\n" : "set-demod classic\n") < 0)
        show_error(ui, "Receiver mode", command_error);
}

static int launch_analog_view(int scan_only)
{
    char exe[512];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n <= 0 || (size_t)n >= sizeof exe) return -1;
    exe[n] = 0;
    char *slash = strrchr(exe, '/');
    if (!slash || (size_t)(slash - exe) + sizeof("/analog_view") > sizeof exe) return -1;
    memcpy(slash, "/analog_view", sizeof("/analog_view"));

    char stop_p[280];
    rk_run_dir_path(stop_p, sizeof stop_p, "stop.req");
    unlink(stop_p);

    pid_t pid = fork();
    if (pid == 0) {
        if (fork() != 0) _exit(0);
        setsid();
        int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) {
            dup2(nul, 0);
            dup2(nul, 1);
            dup2(nul, 2);
            if (nul > 2) close(nul);
        }
        execl(exe, "analog_view", "--video0", scan_only ? "--scan-only" : (char *)NULL, (char *)NULL);
        _exit(127);
    }
    if (pid > 0) waitpid(pid, NULL, 0);
    return pid > 0 ? 0 : -1;
}

static int wait_daemon_ready(tg_ui *ui)
{
    char st_p[256], txt[512];
    snprintf(st_p, sizeof st_p, "%s/analog.status", RK_ANALOG_IPC);
    int64_t t0 = mono_ms();
    int shown_s = -1;
    while (mono_ms() - t0 < STATUS_WAIT_MS) {
        long r = rk_read_text(st_p, txt, sizeof txt);
        if (r > 0 && strstr(txt, "\ncfg=1\n") &&
            (strstr(txt, "\ndemod=classic\n") || strstr(txt, "\ndemod=classic-fallback\n") ||
             strstr(txt, "\ndemod=quadversity\n"))) return 0;
        if (ui) {
            int s = (int)((mono_ms() - t0) / 1000);
            if (s != shown_s) {
                shown_s = s;
                char msg[96];
                snprintf(msg, sizeof msg, "Loading Sparrow2 & starting receiver... %d s", s);
                tg_ui_message(ui, "Recked Analog", msg);
                tg_ui_present(ui);
            }
            int k = tg_ui_key(ui, 150);
            if (k == TG_UI_BACK || k == TG_UI_EXIT) return 1;
        } else {
            usleep(150000);
        }
    }
    return -1;
}

static void load_scan_file(rk_scan_list_t *sc)
{
    char path[256], buf[8192];
    snprintf(path, sizeof path, "%s/scan-results.txt", RK_ANALOG_IPC);
    long n = rk_read_text(path, buf, sizeof buf);
    rk_scan_parse(sc, n >= 0 ? buf : "");
}

/* The mode the receiver reports, not the one asked for (AGENTS.md "Mode Selection"). */
static const char *live_demod_label(const char *buf)
{
    if (strstr(buf, "\ndemod=quadversity\n")) return "Quadversity";
    if (strstr(buf, "\ndemod=classic-fallback\n")) return "Classic (FALLBACK)";
    return "Classic";
}

static void read_live_status(int *live_freq, int *live_link, int *live_dbm, const char **demod)
{
    char path[256];
    static char buf[1024];
    *live_freq = 0;
    *live_link = 0;
    *live_dbm = -115;
    *demod = "Classic";
    snprintf(path, sizeof path, "%s/analog.status", RK_ANALOG_IPC);
    if (rk_read_text(path, buf, sizeof buf) <= 0) return;
    *demod = live_demod_label(buf);
    if (!strncmp(buf, "mode=analog\n", 12)) {
        *live_freq = rk_kv_int(buf, "freq_mhz", 0);
        *live_link = rk_kv_int(buf, "link", 0);
        *live_dbm = rk_kv_int(buf, "signal_db", -115);
    }
}

static const rk_scan_ent_t *find_scan_ent(const rk_scan_list_t *sc, int band, int ch, int freq)
{
    for (int i = 0; i < sc->n; i++) {
        if (sc->e[i].band == band && sc->e[i].ch == ch) return &sc->e[i];
    }
    for (int i = 0; i < sc->n; i++) {
        if (sc->e[i].freq == freq) return &sc->e[i];
    }
    return NULL;
}

static void dbm_bars(int dbm, int hit, char *out, size_t n)
{
    int bars = (dbm + 100) / 8;
    if (bars < 0) bars = 0;
    if (bars > 5) bars = 5;
    char meter[6] = ".....";
    for (int i = 0; i < bars; i++) meter[i] = '#';
    snprintf(out, n, "%s  %d dBm [%s]", hit ? "VIDEO HIT" : "noise", dbm, meter);
}

typedef struct {
    int band;
    int ch;
    int freq;
} row_chan_t;

static int build_rows(const rk_conf_t *c, const rk_scan_list_t *sc, int filter,
                      int on, int live_freq, int live_link,
                      tg_ui_item *items, row_chan_t *map,
                      char labels[RK_SCAN_MAX][32],
                      char details[RK_SCAN_MAX][56],
                      char badges[RK_SCAN_MAX][16],
                      char *filt_val, size_t filt_n,
                      char *assist_val, size_t assist_n,
                      char *std_val, size_t std_n)
{
    items[ROW_SEARCH] = (tg_ui_item){
        sc->n ? "Scan Again" : "Scan Now",
        c->scan_all ? "Scan all bands (incl. L/H)" : "Scan 5 common FPV bands (A/B/E/F/R)",
        "OK",
        TG_ITEM_LINK, 0, 0, 0
    };

    if (filter < 0) snprintf(filt_val, filt_n, "Scan (%d)", sc->n);
    else snprintf(filt_val, filt_n, "%s", RK_BAND_NAMES[filter]);
    items[ROW_FILTER] = (tg_ui_item){
        "Band View",
        filter < 0 ? "Sorted strongest hits first" : "Direct 8-channel band list",
        filt_val,
        TG_ITEM_CHOICE, 0, 0, 0
    };

    snprintf(assist_val, assist_n, "%s", c->rf_assist ? "Race SH+DC" : "Stock RF");
    items[ROW_ASSIST] = (tg_ui_item){
        "RF Assist",
        "Search-Hold + Slow DC-Cal tracking",
        assist_val,
        TG_ITEM_CHOICE, 0, 0, 0
    };

    items[ROW_DEMOD] = (tg_ui_item){
        "Receiver Mode",
        c->quad ? "Fuse 4 antennas before FM (IQ8X4; Classic if unsupported)"
                : "Best antenna by the 4 power meters",
        c->quad ? "Quadversity" : "Classic",
        TG_ITEM_CHOICE, 0, 0, 0
    };

    const char *st = c->std == 2 ? "PAL" : (c->std == 1 ? "NTSC" : "Auto");
    snprintf(std_val, std_n, "%s / %s", st, c->scan_all ? "All" : "Common");
    items[ROW_STD_SCOPE] = (tg_ui_item){
        "TV Std & Scan",
        "Decoder video std & scan range",
        std_val,
        TG_ITEM_CHOICE, 0, 0, 0
    };

    int n = ROW_CH_BASE;
    if (filter < 0) {
        for (int i = 0; i < sc->n && n < ROW_CH_BASE + RK_SCAN_MAX; i++) {
            const rk_scan_ent_t *e = &sc->e[i];
            int idx = n - ROW_CH_BASE;
            map[idx] = (row_chan_t){ e->band, e->ch, e->freq };
            snprintf(labels[idx], 32, "%c%d · %d MHz", RK_BAND_LETTERS[e->band], e->ch + 1, e->freq);
            dbm_bars(e->dbm, e->hit, details[idx], 56);
            badges[idx][0] = 0;
            if (on && live_freq == e->freq)
                snprintf(badges[idx], 16, "%s", live_link ? "LOCKED" : "ACTIVE");
            else if (c->locked && c->band == e->band && c->channel == e->ch)
                snprintf(badges[idx], 16, "SAVED");
            else if (e->hit)
                snprintf(badges[idx], 16, "HIT");
            items[n++] = (tg_ui_item){ labels[idx], details[idx], badges[idx], TG_ITEM_TEXT, 0, 0, 0 };
        }
    } else {
        for (int ch = 0; ch < 8 && n < ROW_CH_BASE + RK_SCAN_MAX; ch++) {
            int freq = RK_BAND_FREQ[filter][ch];
            int idx = n - ROW_CH_BASE;
            map[idx] = (row_chan_t){ filter, ch, freq };
            snprintf(labels[idx], 32, "%c%d · %d MHz", RK_BAND_LETTERS[filter], ch + 1, freq);
            const rk_scan_ent_t *s = find_scan_ent(sc, filter, ch, freq);
            if (s) dbm_bars(s->dbm, s->hit, details[idx], 56);
            else snprintf(details[idx], 56, "not scanned yet");
            badges[idx][0] = 0;
            if (on && live_freq == freq)
                snprintf(badges[idx], 16, "%s", live_link ? "LOCKED" : "ACTIVE");
            else if (c->locked && c->band == filter && c->channel == ch)
                snprintf(badges[idx], 16, "SAVED");
            else if (s && s->hit)
                snprintf(badges[idx], 16, "HIT");
            items[n++] = (tg_ui_item){ labels[idx], details[idx], badges[idx], TG_ITEM_TEXT, 0, 0, 0 };
        }
    }
    return n;
}

static int run_search(tg_ui *ui, const rk_conf_t *c, int *started_for_search)
{
    char scan_p[256];
    snprintf(scan_p, sizeof scan_p, "%s/scan-results.txt", RK_ANALOG_IPC);
    struct stat before = {0};
    stat(scan_p, &before);

    int running = view_is_running();
    if (!running) {
        if (is_flying_armed()) {
            tg_ui_message(ui, "Refused", "Disarm the aircraft before starting Analog.");
            tg_ui_present(ui);
            tg_ui_key(ui, 2000);
            return -1;
        }
        tg_ui_message(ui, "Band Search", "Starting analog receiver...");
        tg_ui_present(ui);
        if (launch_analog_view(1) < 0)
            return show_error(ui, "Scan Failed", "Cannot launch analog_view.");
        *started_for_search = 1;
    }

    int ready = wait_daemon_ready(ui);
    if (ready > 0) return -1;
    if (ready < 0) {
        char path[280], status[256];
        rk_run_dir_path(path, sizeof path, "view.status");
        if (rk_read_text(path, status, sizeof status) > 0) {
            char *msg = strstr(status, "\nmsg=");
            if (msg) {
                msg += 5;
                msg[strcspn(msg, "\r\n")] = 0;
                return show_error(ui, "Receiver not ready", msg);
            }
        }
        return show_error(ui, "Scan Failed", "Receiver readiness timed out. See rk_analogd.log.");
    }

    char cmd[48];
    snprintf(cmd, sizeof cmd, "search %s no-tune\n", c->scan_all ? "all" : "common");
    if (send_cmd(cmd) < 0) return show_error(ui, "Scan Failed", command_error);

    int64_t t0 = mono_ms();
    int shown_s = -1;
    while (mono_ms() - t0 < SCAN_CMD_TIMEOUT_MS) {
        int k = tg_ui_key(ui, 200);
        if (k == TG_UI_BACK || k == TG_UI_EXIT) return -1;
        struct stat now = {0};
        if (stat(scan_p, &now) == 0 &&
            (now.st_ino != before.st_ino || now.st_mtim.tv_sec != before.st_mtim.tv_sec ||
             now.st_mtim.tv_nsec != before.st_mtim.tv_nsec ||
             now.st_size != before.st_size)) {
            char result[96];
            if (rk_read_text(scan_p, result, sizeof result) > 0 && !strncmp(result, "# error=", 8)) {
                static const char *const details[] = {
                    "Unknown receiver error", "Sparrow configuration unavailable", "Cannot set scan bandwidth",
                    "Sparrow scan transport failed", "No channel measurements", "Cannot restore previous channel"
                };
                int code = atoi(result + 8);
                const char *detail = code > 0 && code < (int)(sizeof details / sizeof *details) ? details[code] : details[0];
                char message[96];
                snprintf(message, sizeof message, "%s (scan %d).", detail, code);
                return show_error(ui, "Scan Failed", message);
            }
            return 0;
        }
        int s = (int)((mono_ms() - t0) / 1000);
        if (s != shown_s) {
            shown_s = s;
            char msg[96];
            snprintf(msg, sizeof msg, "Scanning %s bands... %d s  (BACK to close)",
                     c->scan_all ? "all 5.8 GHz" : "common 5.8 GHz", s);
            tg_ui_message(ui, "Recked Band Search", msg);
            tg_ui_present(ui);
        }
    }
    return show_error(ui, "Scan Failed", "No scan result received (timeout).");
}

static int tune_channel(tg_ui *ui, rk_conf_t *c, int band, int ch, int freq)
{
    if (freq < 5470 || freq > 5969)
        return show_error(ui, "Channel unavailable", "This receiver tunes 5470-5969 MHz in the channel list.");
    if (is_flying_armed()) {
        tg_ui_message(ui, "Refused", "Disarm the aircraft before switching to Analog.");
        tg_ui_present(ui);
        tg_ui_key(ui, 2000);
        return -1;
    }
    int running = view_is_running();
    if (running) {
        char cmd[160];
        snprintf(cmd, sizeof cmd,
                 "set-search-hold %d\nset-dc-cal %d\nset-std %s\nset-mode analog band %c ch %d freq %d\n",
                 c->rf_assist ? 1 : 0, c->rf_assist ? 1 : 0,
                 c->std == 2 ? "pal" : (c->std == 1 ? "ntsc" : "auto"),
                 RK_BAND_LETTERS[band], ch + 1, freq);
        if (send_cmd(cmd) < 0) return show_error(ui, "Tune Failed", command_error);
    }

    c->band = band;
    c->channel = ch;
    c->freq = freq;
    c->locked = 1;
    if (rk_conf_save(c) < 0) {
        show_error(ui, "Channel memory", "Cannot save the channel.");
        return running ? 0 : -1;
    }
    if (!running && launch_analog_view(0) < 0)
        return show_error(ui, "Tune Failed", "Cannot launch analog_view.");
    return 0;
}

static int show_receiver_status(tg_ui *ui, int *selected)
{
    char path[280], view[280], receiver[2560];
    rk_run_dir_path(path, sizeof path, "view.status");
    if (rk_read_text(path, view, sizeof view) < 0) view[0] = 0;
    if (rk_read_text(RK_ANALOG_IPC "/analog.status", receiver, sizeof receiver) < 0) receiver[0] = 0;

    char *message = strstr(view, "\nmsg=");
    if (message) {
        message += 5;
        message[strcspn(message, "\r\n")] = 0;
    }
    view[strcspn(view, "\r\n")] = 0;
    char summary[112], fields[112], transport[112], gaps[112], timing[112], pipeline[112];
    int live = *receiver && view_is_running();
    if (live) {
        const char *policy = rk_kv_find(receiver, "antenna_policy");
        const char *antenna = policy && !strncmp(policy, "power-meter\n", sizeof("power-meter\n") - 1)
            ? "Power-meter auto" : "Fixed antenna";
        snprintf(summary, sizeof summary, "%d MHz   USB %d   S2 cfg %d   Video lock %d   %s",
                 rk_kv_int(receiver, "freq_mhz", 0), rk_kv_int(receiver, "usb", 0),
                 rk_kv_int(receiver, "cfg", 0), rk_kv_int(receiver, "link", 0), antenna);
        int video0 = rk_kv_int(receiver, "st_video0", -1);
        char submissions[16] = "--";
        if (video0 >= 0) snprintf(submissions, sizeof submissions, "%d", video0);
        snprintf(fields, sizeof fields, "%d decoded   %d published   %s VIDEO0   %d skipped",
                 rk_kv_int(receiver, "st_fields", 0), rk_kv_int(receiver, "st_published", 0),
                 submissions, rk_kv_int(receiver, "st_shed", 0));
        const char *canvas = rk_kv_find(receiver, "canvas");
        snprintf(transport, sizeof transport, "%s   USB %d prequeued / %d received   %d errors",
                 canvas && !strncmp(canvas, "shared-nv12\n", sizeof("shared-nv12\n") - 1)
                     ? "Shared NV12" : "ARGB file",
                 rk_kv_int(receiver, "st_usb_prefetch", 0), rk_kv_int(receiver, "st_usb_windows", 0),
                 rk_kv_int(receiver, "st_req_err", 0));
        snprintf(gaps, sizeof gaps, "Overrun %d   RX away %d   Other %d   Dropped blocks %d",
                 rk_kv_int(receiver, "st_gap_overrun", 0), rk_kv_int(receiver, "st_gap_away", 0),
                 rk_kv_int(receiver, "st_gap_other", 0),
                 rk_kv_int(receiver, "st_drops", 0) + rk_kv_int(receiver, "st_skipped", 0));
        snprintf(timing, sizeof timing, "Sync %d%%  Decode %d%%  Scale %d%%  USB-to-publish %d ms",
                 rk_kv_int(receiver, "st_loop_pct", 0), rk_kv_int(receiver, "st_dec_pct", 0),
                 rk_kv_int(receiver, "st_scale_pct", 0), rk_kv_int(receiver, "rx_to_publish_us", 0) / 1000);
        snprintf(pipeline, sizeof pipeline, "%d USB blocks  %d empty  %d prepared  %d rejected lines",
                 rk_kv_int(receiver, "st_usb_blocks", 0), rk_kv_int(receiver, "st_usb_empty", 0),
                 rk_kv_int(receiver, "st_prep_blocks", 0), rk_kv_int(receiver, "st_gate_lines", 0));
    } else {
        snprintf(summary, sizeof summary, "Receiver status unavailable");
    }
    tg_ui_item rows[] = {
        { "Viewer", message ? message : "", !strncmp(view, "state=", 6) ? view + 6 : "idle", TG_ITEM_TEXT, 0, 0, 0 },
        { "Receiver", summary, "", TG_ITEM_TEXT, 0, 0, 0 },
        { "Fields in the last second", fields, "", TG_ITEM_TEXT, 0, 0, 0 },
        { "Transport in the last second", transport, "", TG_ITEM_TEXT, 0, 0, 0 },
        { "Sample loss in the last second", gaps, "", TG_ITEM_TEXT, 0, 0, 0 },
        { "Block and line counters", pipeline, "", TG_ITEM_TEXT, 0, 0, 0 },
        { "Processing", timing, "", TG_ITEM_TEXT, 0, 0, 0 },
    };
    int count = live ? (int)(sizeof rows / sizeof *rows) : 2;
    if (*selected >= count) *selected = count - 1;
    tg_ui_list(ui, "Receiver Status", "Classic", rows, count, *selected, "UP/DOWN scroll   BACK close");
    return tg_ui_present(ui);
}

int main(int argc, char **argv)
{
    int entry_search = argc > 1 &&
                       (!strcmp(argv[1], "--entry-search") || !strcmp(argv[1], "--scan"));
    int status_only = argc > 1 && !strcmp(argv[1], "--status");
    int started_for_search = 0;

    /* Prefer non-intrusive GRAPH0 popup card over live VIDEO0. If popup isn't available and
     * VIDEO0 is locked by analog_view, take list.lock to pause VIDEO0 for fullscreen fallback. */
    int list_lock_fd = -1;
    tg_ui *ui = tg_ui_open_popup("twotoz_analog");
    if (!ui) {
        char lp[280];
        rk_run_dir_path(lp, sizeof lp, "list.lock");
        list_lock_fd = open(lp, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (list_lock_fd >= 0) {
            for (int i = 0; i < 20 && flock(list_lock_fd, LOCK_EX | LOCK_NB) != 0; i++)
                usleep(15000);
            usleep(120000);
        }
        ui = tg_ui_open_popup("twotoz_analog");
        if (!ui) {
            if (list_lock_fd >= 0) close(list_lock_fd);
            return 1;
        }
    }

    if (status_only) {
        int selected = 0;
        while (show_receiver_status(ui, &selected) == 0) {
            int key = tg_ui_key(ui, 1000);
            if (key == TG_UI_BACK || key == TG_UI_EXIT) break;
            if (key == TG_UI_UP && selected > 0) selected--;
            if (key == TG_UI_DOWN) selected++;
        }
        tg_ui_close(ui);
        if (list_lock_fd >= 0) close(list_lock_fd);
        return 0;
    }

    rk_conf_t c;
    (void)rk_conf_load(&c);
    rk_scan_list_t sc;
    load_scan_file(&sc);

    if (entry_search) {
        if (run_search(ui, &c, &started_for_search) == 0)
            load_scan_file(&sc);
    }

    int filter = sc.n > 0 ? -1 : c.band; /* -1 = Scan Hits, 0..6 = Band A..H */
    int sel = (sc.n > 0) ? ROW_CH_BASE : ROW_SEARCH;

    static tg_ui_item items[ROW_CH_BASE + RK_SCAN_MAX];
    static row_chan_t map[RK_SCAN_MAX];
    static char labels[RK_SCAN_MAX][32], details[RK_SCAN_MAX][56], badges[RK_SCAN_MAX][16];
    char filt_val[32], assist_val[24], std_val[24];

    for (;;) {
        int on = view_is_running();
        int live_freq = 0, live_link = 0, live_dbm = -115;
        const char *live_demod = "Classic";
        if (on) read_live_status(&live_freq, &live_link, &live_dbm, &live_demod);

        int nitems = build_rows(&c, &sc, filter, on, live_freq, live_link,
                                items, map, labels, details, badges,
                                filt_val, sizeof filt_val,
                                assist_val, sizeof assist_val, std_val, sizeof std_val);
        if (sel >= nitems) sel = nitems > 0 ? nitems - 1 : 0;

        char sub[96];
        if (on && live_freq) {
            snprintf(sub, sizeof sub, "%s · %d MHz · %d dBm · %s", live_demod, live_freq, live_dbm,
                     live_link ? "LOCKED" : "no video");
        } else {
            snprintf(sub, sizeof sub, "%s · %d hits of %d · Saved %c%d (%d MHz)",
                     on ? "Analog starting" : "Digital (standby)",
                     sc.hits, sc.n, RK_BAND_LETTERS[c.band], c.channel + 1, c.freq);
        }

        tg_ui_list(ui, "Recked Channels & Search", sub, items, nitems, sel,
                   "OK tune/select · L/R options · BACK close");
        tg_ui_present(ui);

        int k = tg_ui_key(ui, 1000);
        if (k == TG_UI_NONE) {
            load_scan_file(&sc);
            continue;
        }
        if (k == TG_UI_BACK || k == TG_UI_EXIT) break;
        if (k == TG_UI_UP && sel > 0) sel--;
        else if (k == TG_UI_DOWN && sel + 1 < nitems) sel++;
        else if (k == TG_UI_LEFT || k == TG_UI_RIGHT) {
            int dir = (k == TG_UI_RIGHT) ? 1 : -1;
            if (sel == ROW_FILTER) {
                filter += dir;
                if (filter < -1) filter = RK_NUM_BANDS - 1;
                if (filter >= RK_NUM_BANDS) filter = -1;
                if (filter < 0 && sc.n == 0) filter = dir > 0 ? 0 : RK_NUM_BANDS - 1;
            } else if (sel == ROW_ASSIST) {
                c.rf_assist = !c.rf_assist;
                (void)rk_conf_save(&c);
                if (view_is_running()) sync_rf_opts(ui, &c);
            } else if (sel == ROW_DEMOD) {
                toggle_demod(ui, &c);
            } else if (sel == ROW_STD_SCOPE) {
                int idx = c.std + c.scan_all * 3;
                idx = (idx + 6 + dir) % 6;
                c.std = idx % 3;
                c.scan_all = idx / 3;
                (void)rk_conf_save(&c);
                if (view_is_running()) sync_rf_opts(ui, &c);
            }
        } else if (k == TG_UI_OK) {
            if (sel == ROW_SEARCH) {
                if (run_search(ui, &c, &started_for_search) == 0) {
                    load_scan_file(&sc);
                    if (sc.n > 0) {
                        filter = -1;
                        sel = ROW_CH_BASE;
                    }
                }
            } else if (sel == ROW_FILTER) {
                filter = (filter + 1 >= RK_NUM_BANDS) ? -1 : filter + 1;
                if (filter < 0 && sc.n == 0) filter = 0;
            } else if (sel == ROW_ASSIST) {
                c.rf_assist = !c.rf_assist;
                (void)rk_conf_save(&c);
                if (view_is_running()) sync_rf_opts(ui, &c);
            } else if (sel == ROW_DEMOD) {
                toggle_demod(ui, &c);
            } else if (sel == ROW_STD_SCOPE) {
                int idx = (c.std + c.scan_all * 3 + 1) % 6;
                c.std = idx % 3;
                c.scan_all = idx / 3;
                (void)rk_conf_save(&c);
                if (view_is_running()) sync_rf_opts(ui, &c);
            } else if (sel >= ROW_CH_BASE) {
                const row_chan_t *rc = &map[sel - ROW_CH_BASE];
                if (tune_channel(ui, &c, rc->band, rc->ch, rc->freq) == 0) {
                    started_for_search = 0;
                    break;
                }
            }
        }
    }

    if (started_for_search) {
        char stop[280];
        rk_run_dir_path(stop, sizeof stop, "stop.req");
        int fd = open(stop, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
        if (fd >= 0) close(fd);
    }
    tg_ui_close(ui);
    if (list_lock_fd >= 0) close(list_lock_fd);
    return 0;
}
