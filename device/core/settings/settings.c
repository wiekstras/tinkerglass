/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "tg_ui.h"
#include "tgc.h"

#define MAX_MODS 32
#define MAX_FIELDS 32
#define MAX_OPTS 12
#define TXT 64

static int split(char *s, char sep, char **out, int max);
static void copy(char *dst, const char *src);

typedef struct {
    char type[8], key[40], def[TXT], label[TXT], value[TXT], orig[TXT], unit[12], shown[TXT];
    char opt[MAX_OPTS][TXT];
    int nopt, min, max, step, live;
} field_t;

typedef struct {
    char id[TXT], name[TXT];
    field_t f[MAX_FIELDS];
    int nf;
} modset_t;

static modset_t g_mods[MAX_MODS];
static int g_nmods;

#define MAX_APPS 16
enum { APP_APP, APP_TOGGLE, APP_ACTION };
typedef struct {
    char id[TXT], mod[TXT], label[TXT], subtitle[TXT], state[TXT];
    int kind;
    int want;
    int64_t until;
} app_t;
static app_t g_apps[MAX_APPS];
static int g_napps;

#define REFRESH_MS 1500
#define PENDING_MS 400
#define WANT_MS 8000

static int state_value(const char *text, const char *key, char *out, size_t n) {
    size_t kl = strlen(key);
    for (const char *p = text; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL)
        if (!strncmp(p, key, kl) && p[kl] == '=') {
            const char *v = p + kl + 1;
            size_t l = strcspn(v, "\n");
            if (l >= n) l = n - 1;
            memcpy(out, v, l);
            out[l] = 0;
            return 1;
        }
    return 0;
}

static int run_read(const char *rel, char *out, size_t n) {
    char p[TGC_PATH_MAX];
    tgc_join(p, sizeof p, TG_PATH_RUN, rel);
    return tgc_read(p, out, n) >= 0;
}

static int pid_alive(long pid) {
    char p[48], b[256];
    if (pid <= 1) return 0;
    snprintf(p, sizeof p, "/proc/%ld/stat", pid);
    if (tgc_read(p, b, sizeof b) < 0) return 0;
    const char *rp = strrchr(b, ')');
    return rp && rp[1] == ' ' && rp[2] != 'Z';
}

static int toggle_on(const app_t *a) {
    char b[1024], v[24];
    if (!run_read(a->state, b, sizeof b)) return 0;
    return pid_alive(state_value(b, "pid", v, sizeof v) ? atol(v) : atol(b));
}

typedef struct { char value[TXT], detail[TXT]; uint32_t dot; } status_t;

static void wifi_status(status_t *s) {
    char p[TGC_PATH_MAX], text[1024] = "", state[16] = "", mode[16] = "", ssid[64] = "", addr[48] = "", pid[24] = "";
    snprintf(p, sizeof p, "%s/%s", TG_NETWORK_MOD, TG_NETWORK_STATE_FILE);
    if (run_read(p, text, sizeof text)) {
        state_value(text, "state", state, sizeof state);
        state_value(text, "mode", mode, sizeof mode);
        state_value(text, "ssid", ssid, sizeof ssid);
        state_value(text, "address", addr, sizeof addr);
        state_value(text, "pid", pid, sizeof pid);
    }
    if (!pid_alive(atol(pid))) state[0] = 0;
    int ap = !strcmp(mode, "ap");
    s->detail[0] = 0;
    if (!strcmp(state, "up")) {
        snprintf(s->value, TXT, "%s %s", ap ? "Hosting" : "Joined", ssid);
        snprintf(s->detail, TXT, "%s", *addr ? addr : "no address yet");
        s->dot = TG_UI_DOT_GREEN;
        return;
    }
    if (!strcmp(state, "starting") || !strcmp(state, "stopping")) {
        snprintf(s->value, TXT, "%s", state[2] == 'a' ? (ap ? "Starting hotspot…" : "Connecting…") : "Turning off…");
        s->dot = TG_UI_DOT_AMBER;
        return;
    }
    char cfg[16] = "off", fail[200];
    tgc_cfg_get(TG_NETWORK_MOD, "mode", cfg, sizeof cfg);
    snprintf(p, sizeof p, "%s/failure", TG_NETWORK_MOD);
    if (strcmp(cfg, "off") && run_read(p, fail, sizeof fail)) {
        fail[strcspn(fail, "\n")] = 0;
        snprintf(s->value, TXT, "Failed");
        snprintf(s->detail, TXT, "%s", fail);
        s->dot = TG_UI_DOT_RED;
        return;
    }
    snprintf(s->value, TXT, "Off");
    if (!strcmp(cfg, "off")) snprintf(s->detail, TXT, "Mode is off");
    s->dot = TG_UI_DOT_GREY;
}

static void cast_status(int on, status_t *s) {
    char text[256];
    int v = -1, fps = 0, kbit = 0;
    s->detail[0] = 0;
    if (on && run_read("screencast/viewers", text, sizeof text)) sscanf(text, "%d %d %d", &v, &fps, &kbit);
    if (!on) {
        snprintf(s->value, TXT, "Off");
        s->dot = TG_UI_DOT_GREY;
        return;
    }
    if (v < 0) snprintf(s->value, TXT, "On");
    else snprintf(s->value, TXT, "%d watching", v);
    if (fps > 0) snprintf(s->detail, TXT, "%d fps  ·  %.1f Mbit/s", fps, kbit / 1000.0);
    s->dot = v > 0 ? TG_UI_DOT_GREEN : TG_UI_DOT_BLUE;
}

static void load_apps(void) {
    char p[TGC_PATH_MAX];
    tgc_join(p, sizeof p, TG_PATH_CURRENT, TG_FILE_MENU);
    static char buf[16384];
    if (tgc_read(p, buf, sizeof buf) < 0) return;
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line && g_napps < MAX_APPS; line = strtok_r(NULL, "\n", &save)) {
        char *t[9];
        int n = split(line, '\t', t, 9);
        if (n < 7 || !strncmp(t[0], "core.", 5)) continue;
        const char *kind = n >= 8 ? t[7] : "app";
        if (!strcmp(kind, "hidden")) continue;
        app_t *a = &g_apps[g_napps];
        a->kind = !strcmp(kind, "toggle") && n >= 9 && *t[8] && !strstr(t[8], "..") ? APP_TOGGLE
                : !strcmp(kind, "action") ? APP_ACTION : APP_APP;
        copy(a->id, t[0]);
        copy(a->mod, t[0]);
        char *dot = strrchr(a->mod, '.');
        if (dot) *dot = 0;
        copy(a->label, t[2]);
        copy(a->subtitle, t[3]);
        if (a->kind == APP_TOGGLE) copy(a->state, t[8]);
        a->want = -1;
        g_napps++;
    }
}

static int split(char *s, char sep, char **out, int max) {
    int n = 0;
    while (n < max) {
        out[n++] = s;
        char *t = strchr(s, sep);
        if (!t) break;
        *t = 0;
        s = t + 1;
    }
    return n;
}

static void copy(char *dst, const char *src) { snprintf(dst, TXT, "%s", src); }

static int load_schema(void) {
    char p[TGC_PATH_MAX];
    tgc_join(p, sizeof p, TG_PATH_CURRENT, TG_FILE_SETTINGS);
    static char buf[65536];
    if (tgc_read(p, buf, sizeof buf) < 0) return -1;
    char *save = NULL;
    modset_t *m = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *t[8];
        int n = split(line, '\t', t, 8);
        if (!strcmp(t[0], "live") && m && n >= 3 && !strcmp(t[1], m->id)) {
            for (int i = 0; i < m->nf; i++) if (!strcmp(m->f[i].key, t[2])) m->f[i].live = 1;
        } else if (!strcmp(t[0], "mod") && n >= 3 && g_nmods < MAX_MODS) {
            m = &g_mods[g_nmods++];
            copy(m->id, t[1]);
            copy(m->name, t[2]);
        } else if (m && n >= 5 && !strcmp(t[1], m->id) && m->nf < MAX_FIELDS &&
                   (!strcmp(t[0], "bool") || !strcmp(t[0], "enum") || !strcmp(t[0], "int"))) {
            field_t *f = &m->f[m->nf++];
            snprintf(f->type, sizeof f->type, "%s", t[0]);
            snprintf(f->key, sizeof f->key, "%s", t[2]);
            copy(f->def, t[3]);
            copy(f->label, t[4]);
            copy(f->value, f->def);
            if (n >= 6) {
                char *o[MAX_OPTS];
                int k = split(t[5], '|', o, MAX_OPTS);
                if (!strcmp(f->type, "enum")) {
                    for (int i = 0; i < k; i++) copy(f->opt[i], o[i]);
                    f->nopt = k;
                } else if (k >= 3) {
                    f->min = atoi(o[0]); f->max = atoi(o[1]); f->step = atoi(o[2]);
                    if (k >= 4) snprintf(f->unit, sizeof f->unit, "%s", o[3]);
                }
            }
            if (!strcmp(f->type, "int") && f->step <= 0) { f->min = 0; f->max = 100; f->step = 1; }
        }
    }
    int k = 0;
    for (int i = 0; i < g_nmods; i++) if (g_mods[i].nf) g_mods[k++] = g_mods[i];
    g_nmods = k;
    return 0;
}

/* the values as stored, checked, defaults filled in (the same reader as the mods' cfg_get) */
static void load_values(modset_t *m) {
    for (int i = 0; i < m->nf; i++) {
        char v[TGC_CFG_VALUE];
        if (tgc_cfg_get(m->id, m->f[i].key, v, sizeof v) >= 0) copy(m->f[i].value, v);
        copy(m->f[i].orig, m->f[i].value);
    }
}

static int save_mod(modset_t *m, int *reload) {
    const char *k[MAX_FIELDS], *v[MAX_FIELDS];
    int n = 0;
    for (int i = 0; i < m->nf; i++)
        if (strcmp(m->f[i].value, m->f[i].orig)) {
            k[n] = m->f[i].key; v[n++] = m->f[i].value;
            if (!m->f[i].live) *reload = 1;
        }
    if (!n || tgc_cfg_set(m->id, n, k, v, NULL, NULL, 0) < 0) return n ? -1 : 0;
    for (int i = 0; i < m->nf; i++) copy(m->f[i].orig, m->f[i].value);
    return 0;
}

/* step a field: dir -1/+1; OK on a toggle flips it */
static void change(field_t *f, int dir) {
    if (!strcmp(f->type, "bool")) {
        copy(f->value, f->value[0] == '1' ? "0" : "1");
    } else if (!strcmp(f->type, "enum") && f->nopt) {
        int cur = 0;
        for (int i = 0; i < f->nopt; i++) if (!strcmp(f->opt[i], f->value)) cur = i;
        cur = (cur + dir + f->nopt) % f->nopt;
        copy(f->value, f->opt[cur]);
    } else if (!strcmp(f->type, "int")) {
        int v = atoi(f->value) + dir * f->step;
        if (v < f->min) v = f->min;
        if (v > f->max) v = f->max;
        snprintf(f->value, TXT, "%d", v);
    }
}

enum { ACT_NONE = -1, ACT_REBOOT, ACT_STOP, ACT_OFF };
#define ACTIONS 3

#define NOTE_MS 1500

/* Ask the session (the file it watches; the settings app runs in the session's domain, so it
 * may read and write its run dir): 1 written. */
static int request(const char *dir, const char *file, const char *what) {
    char p[TGC_PATH_MAX];
    tgc_join(p, sizeof p, dir, file);
    if (tgc_write_str(p, what) < 0) {
        tgc_log('E', "settings", "cannot write %s: %s", p, strerror(errno));
        return 0;
    }
    tgc_log('I', "settings", "%s requested", file);
    return 1;
}

static void launch(const app_t *a) {
    char p[TGC_PATH_MAX], line[TXT + 2];
    tgc_join(p, sizeof p, TG_PATH_RUN, TG_FILE_LAUNCH_REQ);
    int len = snprintf(line, sizeof line, "%s\n", a->id);
    if (tgc_write_atomic(p, line, (size_t)len, 0644) < 0)
        tgc_log('E', "settings", "cannot request %s: %s", a->id, strerror(errno));
}

static int have_mod(const char *id) {
    for (int i = 0; i < g_napps; i++) if (!strcmp(g_apps[i].mod, id)) return 1;
    return 0;
}

enum { R_NONE, R_APP, R_MOD, R_ACT };
#define ROWS (4 + 2 + MAX_APPS + MAX_MODS + ACTIONS)

int main(void) {
    tgc_log('I', "settings", "start");
    if (load_schema() < 0) tgc_log('W', "settings", "no settings file in the installed version");
    for (int i = 0; i < g_nmods; i++) load_values(&g_mods[i]);
    load_apps();
    int open_app = -1;

    tg_ui *ui = tg_ui_open_popup("settings");
    if (!ui) return 1;

    static const struct { const char *label, *detail; int danger; } acts[ACTIONS] = {
        { "Reboot goggles", NULL, 1 },
        { "Stop mods", "Until the next power-on", 0 },
        { "Turn tinkerglass off", "Also at power-on", 1 },
    };
    int page = -1;
    int sel = 0, sel_home = 0, changed = 0, dirty = 0, done = ACT_NONE;
    const char *note = NULL;
    for (;;) {
        tg_ui_item items[ROWS + MAX_FIELDS];
        int what[ROWS + MAX_FIELDS], idx[ROWS + MAX_FIELDS], n = 0, pending = 0;
        status_t wifi, cast;
        char modn[MAX_MODS][TXT];
#define ADD(w, i, ...) do { what[n] = (w); idx[n] = (i); items[n++] = (tg_ui_item){ __VA_ARGS__ }; } while (0)
        if (page < 0) {
            int cast_on = 0;
            for (int i = 0; i < g_napps; i++) {
                app_t *a = &g_apps[i];
                if (a->kind != APP_TOGGLE) continue;
                int on = toggle_on(a);
                if (a->want >= 0 && (on == a->want || tgc_mono_ms() > a->until)) a->want = -1;
                if (!strcmp(a->mod, "screencast")) cast_on = on;
            }
            int show_wifi = have_mod(TG_NETWORK_MOD), show_cast = have_mod("screencast");
            if (show_wifi || show_cast) ADD(R_NONE, 0, .label = "STATUS", .kind = TG_ITEM_HEADER);
            if (show_wifi) {
                wifi_status(&wifi);
                ADD(R_NONE, 0, .label = "Wi-Fi", .value = wifi.value, .detail = *wifi.detail ? wifi.detail : NULL,
                    .kind = TG_ITEM_TEXT, .dot = wifi.dot);
            }
            if (show_cast) {
                cast_status(cast_on, &cast);
                ADD(R_NONE, 0, .label = "Screen Cast", .value = cast.value, .detail = *cast.detail ? cast.detail : NULL,
                    .kind = TG_ITEM_TEXT, .dot = cast.dot);
            }
            if (g_napps) ADD(R_NONE, 0, .label = "CONTROLS", .kind = TG_ITEM_HEADER);
            for (int i = 0; i < g_napps; i++) {
                app_t *a = &g_apps[i];
                const char *sub = *a->subtitle ? a->subtitle : NULL;
                if (a->kind == APP_TOGGLE) {
                    int on = a->want >= 0 ? a->want : toggle_on(a);
                    if (a->want >= 0) pending = 1;
                    ADD(R_APP, i, .label = a->label, .kind = TG_ITEM_TOGGLE, .value = on ? "1" : "0",
                        .detail = a->want >= 0 ? (a->want ? "Starting…" : "Stopping…") : sub);
                } else {
                    ADD(R_APP, i, .label = a->label, .detail = sub,
                        .kind = a->kind == APP_ACTION ? TG_ITEM_ACTION : TG_ITEM_SUBMENU);
                }
            }
            if (g_nmods) ADD(R_NONE, 0, .label = "MOD SETTINGS", .kind = TG_ITEM_HEADER);
            for (int i = 0; i < g_nmods; i++) {
                snprintf(modn[i], TXT, "%d setting%s", g_mods[i].nf, g_mods[i].nf == 1 ? "" : "s");
                ADD(R_MOD, i, .label = g_mods[i].name, .value = modn[i], .kind = TG_ITEM_SUBMENU);
            }
            ADD(R_NONE, 0, .label = "SYSTEM", .kind = TG_ITEM_HEADER);
            for (int i = 0; i < ACTIONS; i++)
                ADD(R_ACT, i, .label = acts[i].label, .detail = acts[i].detail, .kind = TG_ITEM_ACTION, .danger = acts[i].danger);
            sel = sel_home = tg_ui_move(items, n, sel_home, 0);
            tg_ui_list(ui, "Tinkerglass", NULL, items, n, sel, "Back  close");
        } else {
            modset_t *m = &g_mods[page];
            for (int i = 0; i < m->nf; i++) {
                field_t *f = &m->f[i];
                if (!strcmp(f->type, "int")) {   /* a slider: the bar and the value with its unit */
                    snprintf(f->shown, sizeof f->shown, "%s%s%s", f->value, *f->unit && strcmp(f->unit, "%") ? " " : "", f->unit);
                    ADD(R_NONE, i, .label = f->label, .value = f->shown, .kind = TG_ITEM_SLIDER,
                        .pos = atoi(f->value), .min = f->min, .max = f->max);
                } else {
                    ADD(R_NONE, i, .label = f->label, .value = f->value,
                        .kind = !strcmp(f->type, "bool") ? TG_ITEM_TOGGLE : f->nopt > 2 ? TG_ITEM_PICKER : TG_ITEM_CHOICE);
                }
            }
            if (dirty) ADD(R_ACT, 0, .label = "Apply changes", .kind = TG_ITEM_ACTION);
            else ADD(R_NONE, 0, .label = "No changes to apply", .kind = TG_ITEM_TEXT);
            sel = tg_ui_move(items, n, sel, 0);
            tg_ui_note(ui, note);
            tg_ui_list(ui, m->name, dirty ? "Not applied yet" : NULL, items, n, sel, dirty ? "Back  apply or discard" : "Back  done");
        }
#undef ADD
        tg_ui_present(ui);

        int k = tg_ui_key(ui, note ? NOTE_MS : page >= 0 ? -1 : pending ? PENDING_MS : REFRESH_MS);
        note = NULL;
        if (k == TG_UI_NONE) continue;
        if (k == TG_UI_EXIT) break;
        if (k == TG_UI_UP || k == TG_UI_DOWN) {
            int to = tg_ui_move(items, n, sel, k == TG_UI_UP ? -1 : 1);
            if (to >= 0) { if (page < 0) sel_home = to; else sel = to; }
            continue;
        }
        if (sel < 0) { if (k == TG_UI_BACK && page < 0) break; if (k == TG_UI_BACK) page = -1; continue; }
        if (page < 0) {
            if (k == TG_UI_BACK) break;
            if (k != TG_UI_OK && !(k == TG_UI_RIGHT && items[sel].kind == TG_ITEM_SUBMENU)) continue;
            if (what[sel] == R_APP) {
                app_t *a = &g_apps[idx[sel]];
                if (a->kind == APP_APP) { open_app = idx[sel]; break; }
                if (a->kind == APP_TOGGLE) {
                    a->want = !(a->want >= 0 ? a->want : toggle_on(a));
                    a->until = tgc_mono_ms() + WANT_MS;
                }
                launch(a);
            } else if (what[sel] == R_MOD) {
                page = idx[sel]; sel = 0; dirty = 0;
            } else if (what[sel] == R_ACT) {
                int act = idx[sel], a;
                if (act == ACT_REBOOT) a = tg_ui_confirm(ui, "Reboot the goggles?", "The mods start again after the reboot.", "Reboot", 1);
                else if (act == ACT_STOP) a = tg_ui_confirm(ui, "Stop the mods?", "Until the next power-on. Settings stay.", "Stop", 0);
                else a = tg_ui_confirm(ui, "Turn tinkerglass off?", "Also at power-on, until you turn it on from the PC.", "Turn off", 1);
                if (a < 0) break;
                if (!a) continue;
                if (act == ACT_REBOOT) {
                    if (tgc_power_request(0) == 0) done = ACT_REBOOT;
                    else tgc_log('E', "settings", "cannot request the reboot: %s", strerror(errno));
                } else if (act == ACT_STOP) {
                    if (request(TG_PATH_RUN, TG_FILE_STOP_REQ, "stop\n")) done = ACT_STOP;
                } else {
                    /* the kill switch first: a stop that lands alone must not start again */
                    if (request(TG_PATH_STATE, TG_FILE_DISABLED, "disabled\n")) done = ACT_OFF;
                    if (request(TG_PATH_RUN, TG_FILE_STOP_REQ, "stop\n")) done = ACT_OFF;
                }
                if (done != ACT_NONE) break;
            }
        } else {
            modset_t *m = &g_mods[page];
            int apply = 0;
            if (k == TG_UI_BACK) {
                if (dirty) {
                    int a = tg_ui_confirm(ui, "Apply changes?", "Back leaves them unsaved.", "Apply", 0);
                    if (a < 0) break;
                    if (a) apply = 1;
                    else { load_values(m); dirty = 0; }
                }
                if (!apply) { page = -1; continue; }
            } else if (what[sel] == R_ACT) {
                apply = k == TG_UI_OK;
            } else if (items[sel].kind == TG_ITEM_PICKER) {
                field_t *f = &m->f[idx[sel]];
                if (k != TG_UI_OK) continue;
                const char *opts[MAX_OPTS];
                int cur = 0;
                for (int i = 0; i < f->nopt; i++) { opts[i] = f->opt[i]; if (!strcmp(f->opt[i], f->value)) cur = i; }
                int to = tg_ui_pick(ui, f->label, opts, f->nopt, cur);
                if (to == -2) break;
                if (to >= 0 && to != cur) { copy(f->value, f->opt[to]); dirty = 1; }
            } else if (k == TG_UI_LEFT || k == TG_UI_RIGHT || k == TG_UI_OK) {
                field_t *f = &m->f[idx[sel]];
                if (k == TG_UI_OK && strcmp(f->type, "bool")) continue;
                change(f, k == TG_UI_LEFT ? -1 : 1);
                dirty = 1;
            }
            if (apply) {
                if (save_mod(m, &changed) == 0) {
                    dirty = 0;
                    note = "Applied";
                    tgc_log('I', "settings", "%s: applied", m->id);
                } else {
                    note = "Not applied";
                    tgc_log('E', "settings", "cannot save %s", m->id);
                }
                if (k == TG_UI_BACK && !dirty) page = -1;
            }
        }
    }

    if (done == ACT_REBOOT) {
        tg_ui_message(ui, "Rebooting…", NULL);
        tg_ui_present(ui);
        usleep(1500000);
    } else if (done == ACT_STOP) {
        tg_ui_message(ui, "Stopping mods…", NULL);
        tg_ui_present(ui);
        usleep(800000);
    } else if (done == ACT_OFF) {
        tg_ui_message(ui, "Turning off…", NULL);
        tg_ui_present(ui);
        usleep(800000);
    } else if (changed) {
        tg_ui_message(ui, "Applying…", NULL);
        tg_ui_present(ui);
        usleep(600000);
    }
    tg_ui_close(ui);
    if (changed) {
        char p[TGC_PATH_MAX];
        tgc_join(p, sizeof p, TG_PATH_RUN, TG_FILE_RELOAD_REQ);
        tgc_write_str(p, "settings\n");
        tgc_log('I', "settings", "settings changed: reload requested");
    }
    if (open_app >= 0) launch(&g_apps[open_app]);
    return 0;
}
