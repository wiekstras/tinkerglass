/*
 * tinkerglass_settings — the goggles' settings screen for every installed mod.
 *
 * Reads the settings schema the host wrote into the installed version
 * (current/settings, from each mod's config in mod.json), shows the mods and
 * their settings with tg_ui, and saves every change to config/<id>.conf at
 * once, through the writer every client shares (tgc_cfg_set). When something changed, leaving asks tgd to reload the UI
 * (run/reload.req), so the mods read their new settings; settings marked live
 * are picked up by their mod at once and need no reload.
 *
 * Numbers (int settings) are sliders: left/right step by the setting's step. Toggles say ON or
 * OFF next to the switch; every saved change shows "Saved" on the title line for a moment.
 * Buttons: up/down choose, left/right change, OK toggles or steps, back goes
 * back (and closes from the first page), back held closes from anywhere.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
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

typedef struct {
    char type[8], key[40], def[TXT], label[TXT], value[TXT], unit[12], shown[TXT];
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

/* split s at tabs in place; returns the number of fields */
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
    return 0;
}

/* the values as stored, checked, defaults filled in (the same reader as the mods' cfg_get) */
static void load_values(modset_t *m) {
    for (int i = 0; i < m->nf; i++) {
        char v[TGC_CFG_VALUE];
        if (tgc_cfg_get(m->id, m->f[i].key, v, sizeof v) >= 0) copy(m->f[i].value, v);
    }
}

/* Store one field through the shared writer (checked, merged, atomic). */
static int save_value(const modset_t *m, const field_t *f) {
    const char *k = f->key, *v = f->value;
    return tgc_cfg_set(m->id, 1, &k, &v, NULL, NULL, 0);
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

/* The list ends with what acts on tinkerglass itself, not on a mod's settings: the session stops
 * for this power-on, or for good (the kill switch), or the goggles restart. All three end this
 * app: the session stops it with the rest. */
enum { ACT_NONE = -1, ACT_REBOOT, ACT_STOP, ACT_OFF };
#define ACTIONS 3

#define HINT_MODS "Up/Down  choose   ·   OK  open   ·   Back  close"
#define HINT_FIELDS "Up/Down  choose   ·   Left/Right  change   ·   Back  done"
#define NOTE_MS 1500               /* how long "Saved" shows after a change */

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

int main(void) {
    tgc_log('I', "settings", "start");
    if (load_schema() < 0) tgc_log('W', "settings", "no settings file in the installed version");
    for (int i = 0; i < g_nmods; i++) load_values(&g_mods[i]);

    tg_ui *ui = tg_ui_open_popup("settings");
    if (!ui) return 1;

    static const struct { const char *label, *detail; } acts[ACTIONS] = {
        { "Reboot the goggles", "They restart with the mods as they are" },
        { "Stop the mods for now", "Off until the next power-on; start at power-on stays" },
        { "Turn tinkerglass off", "No start at power-on either, until turned back on" },
    };
    int page = -1;                 /* -1: the list (mods and the actions), else index of the mod */
    int sel_mod = 0, sel = 0, changed = 0, done = ACT_NONE;
    const char *note = NULL;       /* after a change: shown until the next key or NOTE_MS */
    for (;;) {
        tg_ui_item items[MAX_FIELDS > MAX_MODS + ACTIONS ? MAX_FIELDS : MAX_MODS + ACTIONS];
        char details[MAX_MODS + ACTIONS][TXT];
        if (page < 0) {
            int n = 0;
            for (int i = 0; i < g_nmods; i++, n++) {
                snprintf(details[n], TXT, "%d setting%s", g_mods[i].nf, g_mods[i].nf == 1 ? "" : "s");
                items[n] = (tg_ui_item){ g_mods[i].name, details[n], NULL, TG_ITEM_LINK, 0, 0, 0 };
            }
            for (int i = 0; i < ACTIONS; i++, n++)
                items[n] = (tg_ui_item){ acts[i].label, acts[i].detail, NULL, TG_ITEM_LINK, 0, 0, 0 };
            tg_ui_list(ui, "Settings", "tinkerglass", items, n, sel_mod, HINT_MODS);
        } else {
            modset_t *m = &g_mods[page];
            for (int i = 0; i < m->nf; i++) {
                field_t *f = &m->f[i];
                if (!strcmp(f->type, "int")) {   /* a slider: the bar and the value with its unit */
                    snprintf(f->shown, sizeof f->shown, "%s%s%s", f->value, *f->unit && strcmp(f->unit, "%") ? " " : "", f->unit);
                    items[i] = (tg_ui_item){ f->label, NULL, f->shown, TG_ITEM_SLIDER,
                                             atoi(f->value), f->min, f->max };
                    continue;
                }
                int kind = !strcmp(f->type, "bool") ? TG_ITEM_TOGGLE : TG_ITEM_CHOICE;
                items[i] = (tg_ui_item){ f->label, NULL, f->value, kind, 0, 0, 0 };
            }
            int live = 1;
            for (int i = 0; i < m->nf; i++) live &= m->f[i].live;
            tg_ui_note(ui, note);
            tg_ui_list(ui, m->name, live ? "Changes apply at once" : "Changes apply when you leave", items, m->nf,
                       sel, HINT_FIELDS);
        }
        tg_ui_present(ui);

        int k = tg_ui_key(ui, note ? NOTE_MS : -1);
        note = NULL;
        if (k == TG_UI_NONE) continue;
        if (k == TG_UI_EXIT) break;
        if (page < 0) {
            int n = g_nmods + ACTIONS;
            if (k == TG_UI_BACK) break;
            if (k == TG_UI_UP) sel_mod = (sel_mod + n - 1) % n;
            else if (k == TG_UI_DOWN) sel_mod = (sel_mod + 1) % n;
            else if (k == TG_UI_OK || k == TG_UI_RIGHT) {
                if (sel_mod < g_nmods) { page = sel_mod; sel = 0; continue; }
                int act = ACT_REBOOT + (sel_mod - g_nmods);
                if (act == ACT_REBOOT) {
                    tg_ui_message(ui, "Reboot the goggles?", "OK restarts them; Back cancels.");
                    tg_ui_present(ui);
                    int a = tg_ui_key(ui, -1);
                    if (a == TG_UI_EXIT || a == TG_UI_BACK) continue;
                    if (tgc_power_request(0) == 0) done = ACT_REBOOT;
                    else tgc_log('E', "settings", "cannot request the reboot: %s", strerror(errno));
                } else if (act == ACT_STOP) {
                    if (request(TG_PATH_RUN, TG_FILE_STOP_REQ, "stop\n")) done = ACT_STOP;
                } else {
                    tg_ui_message(ui, "Turn tinkerglass off?",
                                  "No mods now or at power-on, until you turn them back on from the "
                                  "web app or `tg boot on`. OK turns them off; Back cancels.");
                    tg_ui_present(ui);
                    int a = tg_ui_key(ui, -1);
                    if (a == TG_UI_EXIT || a == TG_UI_BACK) continue;
                    /* the kill switch first: a stop that lands alone must not start again */
                    if (request(TG_PATH_STATE, TG_FILE_DISABLED, "disabled\n")) done = ACT_OFF;
                    if (request(TG_PATH_RUN, TG_FILE_STOP_REQ, "stop\n")) done = ACT_OFF;
                }
            }
        } else {
            modset_t *m = &g_mods[page];
            if (k == TG_UI_BACK) { page = -1; continue; }
            if (!m->nf) continue;
            if (k == TG_UI_UP) sel = (sel + m->nf - 1) % m->nf;
            else if (k == TG_UI_DOWN) sel = (sel + 1) % m->nf;
            else if (k == TG_UI_LEFT || k == TG_UI_RIGHT || k == TG_UI_OK) {
                change(&m->f[sel], k == TG_UI_LEFT ? -1 : 1);
                if (save_value(m, &m->f[sel]) == 0) {
                    if (!m->f[sel].live) changed = 1;
                    note = "Saved";
                    tgc_log('I', "settings", "%s: %s=%s", m->id, m->f[sel].key, m->f[sel].value);
                } else {
                    note = "Not saved";
                    tgc_log('E', "settings", "cannot save %s", m->id);
                }
            }
        }
    }

    if (done == ACT_REBOOT) {
        tg_ui_message(ui, "Rebooting…", "The goggles restart with the mods as they are.");
        tg_ui_present(ui);
        usleep(1500000);
    } else if (done == ACT_STOP) {
        tg_ui_message(ui, "Stopping the mods…", "The normal menu comes back. Start at power-on stays as it is.");
        tg_ui_present(ui);
        usleep(800000);
    } else if (done == ACT_OFF) {
        tg_ui_message(ui, "Turning tinkerglass off…",
                      "The normal menu comes back, here and at every power-on, until you turn it on again.");
        tg_ui_present(ui);
        usleep(800000);
    } else if (changed) {
        tg_ui_message(ui, "Applying…", "The menu restarts with your settings.");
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
    return 0;
}
