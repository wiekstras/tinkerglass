/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "tg_status.h"
#include "tg_ui.h"
#include "tgc.h"

#define MAX_MODS 32
#define MAX_FIELDS 32
#define MAX_OPTS 12
#define TXT 64
#define MAX_ROWS 320
#define LOG_LINES 64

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
    char id[TXT], mod[TXT], label[TXT], subtitle[TXT], state[TXT], run[TGC_PATH_MAX];
    int kind;
    int want;
    int64_t until;
} app_t;
static app_t g_apps[MAX_APPS];
static int g_napps;

/* a mod as Home shows it: what its mod.json `home` declares (docs/mods.md) and its status file now */
typedef struct {
    char id[TXT], label[TXT], glyph[16], status[TXT], idle[TXT], hint[TXT], footer[24], cycle[40], cycle_entry[TXT];
    int order, declared, card, live;
    tg_status st;
} home_t;
static home_t g_home[MAX_MODS];
static int g_nhome;

typedef struct { char label[24], path[TGC_PATH_MAX]; } source_t;
static source_t g_sources[TG_HOME_SOURCES];
static int g_nsources;

static const uint32_t TONE_DOT[] = { TG_UI_DOT_GREY, TG_UI_DOT_GREEN, TG_UI_DOT_AMBER, TG_UI_DOT_RED, TG_UI_DOT_BLUE };

#define REFRESH_MS 1500
#define PENDING_MS 400
#define WANT_MS 8000
#define NOTE_MS 1500

static char g_str[320][192];
static int g_strn;
static int g_home_seed, g_seeded;
static int g_error_total;
static char g_err_text[TG_HOME_ERRORS][176], g_err_time[TG_HOME_ERRORS][12];
static int g_err_src[TG_HOME_ERRORS], g_nerr;

static const char *strf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static const char *strf(const char *fmt, ...) {
    char *b = g_str[g_strn++ % 320];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, 192, fmt, ap);
    va_end(ap);
    return b;
}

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

/* the newest part of a log: tgc_read stops at its buffer, which would keep the oldest lines */
static long read_tail(const char *path, char *buf, size_t n) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    off_t end = lseek(fd, 0, SEEK_END), start = end > (off_t)n - 1 ? end - (off_t)n + 1 : 0;
    if (lseek(fd, start, SEEK_SET) < 0) { close(fd); return -1; }
    size_t got = 0;
    while (got + 1 < n) {
        ssize_t r = read(fd, buf + got, n - 1 - got);
        if (r < 0) { if (errno == EINTR) continue; close(fd); return -1; }
        if (!r) break;
        got += (size_t)r;
    }
    close(fd);
    buf[got] = 0;
    if (start > 0) {
        char *nl = strchr(buf, '\n');
        size_t skip = nl ? (size_t)(nl + 1 - buf) : got;
        memmove(buf, buf + skip, got - skip + 1);
        got -= skip;
    }
    return (long)got;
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

static home_t *home_find(const char *id) {
    for (int i = 0; i < g_nhome; i++) if (!strcmp(g_home[i].id, id)) return &g_home[i];
    return NULL;
}

static home_t *home_add(const char *id, const char *label) {
    home_t *h = home_find(id);
    if (h || g_nhome >= MAX_MODS) return h;
    h = &g_home[g_nhome++];
    copy(h->id, id);
    copy(h->label, label);
    h->order = TG_HOME_ORDER;
    return h;
}

/* the mods with a home first, in their order, then every other mod with an entry or settings */
static void home_load(void) {
    for (int i = 0; i < g_napps; i++) home_add(g_apps[i].mod, g_apps[i].label);
    for (int i = 0; i < g_nmods; i++) home_add(g_mods[i].id, g_mods[i].name);
    for (int i = 1; i < g_nhome; i++)
        for (int j = i; j > 0 && g_home[j - 1].order > g_home[j].order; j--) {
            home_t t = g_home[j];
            g_home[j] = g_home[j - 1];
            g_home[j - 1] = t;
        }
}

static void home_refresh(void) {
    for (int i = 0; i < g_nhome; i++) {
        home_t *h = &g_home[i];
        char rel[2 * TXT + 2], text[TG_HOME_STATUS_MAX], stat[512], sp[48];
        h->live = 0;
        snprintf(rel, sizeof rel, "%s/%s", strncmp(h->id, "core.", 5) ? h->id : h->id + 5, h->status);
        if (!h->declared || !run_read(rel, text, sizeof text)) continue;
        tg_status_parse(text, &h->st);
        snprintf(sp, sizeof sp, "/proc/%ld/stat", h->st.pid);
        h->live = tg_status_alive(&h->st, h->st.pid > 1 && tgc_read(sp, stat, sizeof stat) >= 0 ? stat : NULL);
    }
}

static int home_icon(const home_t *h) {
    int icon = tg_ui_icon_named(h->live && *h->st.glyph ? h->st.glyph : h->glyph);
    return icon ? icon : TG_ICON_SETTINGS;
}

static void source_add(const char *label, const char *mod, const char *file) {
    if (g_nsources >= TG_HOME_SOURCES) return;
    source_t *s = &g_sources[g_nsources++];
    char rel[2 * TXT + 2];
    snprintf(s->label, sizeof s->label, "%s", label);
    snprintf(rel, sizeof rel, "%s/%s", mod, file);
    tgc_join(s->path, sizeof s->path, TG_PATH_RUN, rel);
}

#define HOME_DEVICES (TG_HOME_PEERS * 2)

typedef struct {
    char addr[48], name[48], what[48];
    int device, viewer;
} conn_t;

static conn_t g_conn[HOME_DEVICES];
static int g_nconn;

/* every live status's devices and viewers, one row per address */
static void home_conns(void) {
    g_nconn = 0;
    for (int i = 0; i < g_nhome; i++) {
        if (!g_home[i].live) continue;
        for (int k = 0; k < g_home[i].st.npeer; k++) {
            const tg_status_peer *p = &g_home[i].st.peer[k];
            conn_t *c = NULL;
            for (int j = 0; j < g_nconn && !c; j++) if (!strcmp(g_conn[j].addr, p->addr)) c = &g_conn[j];
            if (!c) {
                if (g_nconn >= HOME_DEVICES) continue;
                c = &g_conn[g_nconn++];
                memset(c, 0, sizeof *c);
                snprintf(c->addr, sizeof c->addr, "%s", p->addr);
            }
            if (p->viewer) {
                c->viewer = 1;
                snprintf(c->what, sizeof c->what, "%s", p->name);
            } else {
                c->device = 1;
                if (*p->name) snprintf(c->name, sizeof c->name, "%s", p->name);
            }
        }
    }
}

static void uptime_text(char *out, size_t n) {
    char p[TGC_PATH_MAX], b[64];
    out[0] = 0;
    if (tgc_read(tgc_path(p, sizeof p, "/proc/uptime"), b, sizeof b) < 0) return;
    long t = (long)atof(b), d = t / 86400, h = (t % 86400) / 3600, m = (t % 3600) / 60;
    if (d) snprintf(out, n, "Up %ldd %ldh", d, h);
    else if (h) snprintf(out, n, "Up %ldh %ldm", h, m);
    else snprintf(out, n, "Up %ldm", m);
}

static void storage_text(char *out, size_t n) {
    char p[TGC_PATH_MAX];
    struct statvfs v;
    out[0] = 0;
    if (statvfs(tgc_path(p, sizeof p, TG_PATH_DATA_ROOT), &v) < 0 || !v.f_blocks) return;
    unsigned long long used = v.f_blocks - v.f_bfree;
    snprintf(out, n, "data %llu%% used", used * 100 / v.f_blocks);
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
        snprintf(a->run, sizeof a->run, "%s", t[5]);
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
        home_t *h = n >= 2 ? home_find(t[1]) : NULL;
        if (!strcmp(t[0], "live") && m && n >= 3 && !strcmp(t[1], m->id)) {
            for (int i = 0; i < m->nf; i++) if (!strcmp(m->f[i].key, t[2])) m->f[i].live = 1;
        } else if (!strcmp(t[0], "mod") && n >= 3 && g_nmods < MAX_MODS) {
            m = &g_mods[g_nmods++];
            copy(m->id, t[1]);
            copy(m->name, t[2]);
        } else if (!strcmp(t[0], "home") && n >= 8 && (h = home_add(t[1], t[5]))) {
            h->declared = 1;
            h->order = atoi(t[2]);
            snprintf(h->glyph, sizeof h->glyph, "%s", t[3]);
            copy(h->status, t[4]);
            copy(h->label, t[5]);
            copy(h->idle, t[6]);
            copy(h->hint, t[7]);
        } else if (!strcmp(t[0], "card") && h) {
            h->card = 1;
        } else if (!strcmp(t[0], "footer") && h && n >= 3) {
            snprintf(h->footer, sizeof h->footer, "%s", t[2]);
        } else if (!strcmp(t[0], "cycle") && h && n >= 3) {
            snprintf(h->cycle, sizeof h->cycle, "%s", t[2]);
            if (n >= 4) copy(h->cycle_entry, t[3]);
        } else if (!strcmp(t[0], "log") && h && n >= 4) {
            source_add(t[2], h->id, t[3]);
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

static void load_values(modset_t *m) {
    for (int i = 0; i < m->nf; i++) {
        char v[TGC_CFG_VALUE];
        copy(m->f[i].value, m->f[i].def);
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

static void launch_id(const char *id) {
    char p[TGC_PATH_MAX], line[TXT + 2];
    tgc_join(p, sizeof p, TG_PATH_RUN, TG_FILE_LAUNCH_REQ);
    int len = snprintf(line, sizeof line, "%s\n", id);
    if (tgc_write_atomic(p, line, (size_t)len, 0644) < 0)
        tgc_log('E', "settings", "cannot request %s: %s", id, strerror(errno));
}

static void toggle_app(app_t *a) {
    a->want = !(a->want >= 0 ? a->want : toggle_on(a));
    a->until = tgc_mono_ms() + WANT_MS;
    launch_id(a->id);
}

enum { TAB_HOME, TAB_APPS, TAB_MODS, TAB_LOGS, TAB_SYSTEM, NTABS };
enum { R_NONE = -1, R_APP, R_MOD, R_ACT, R_FIELD, R_APPLY, R_SRC, R_LVL, R_MODF, R_HOME, R_ERR };

typedef struct { tg_ui_item it[MAX_ROWS]; int what[MAX_ROWS]; int idx[MAX_ROWS]; int n; } frame_t;

static void add(frame_t *f, int what, int idx, tg_ui_item it) {
    if (f->n >= MAX_ROWS) return;
    f->it[f->n] = it;
    f->what[f->n] = what;
    f->idx[f->n] = idx;
    f->n++;
}

static int field_nopt(const field_t *f) { return !strcmp(f->type, "enum") ? f->nopt : 0; }

static void shown_value(field_t *f) {
    snprintf(f->shown, sizeof f->shown, "%s%s%s", f->value, *f->unit && strcmp(f->unit, "%") ? " " : "", f->unit);
}

static int mod_changes(const modset_t *m) {
    int n = 0;
    for (int i = 0; i < m->nf; i++) if (strcmp(m->f[i].value, m->f[i].orig)) n++;
    return n;
}

static const char *change_preview(const modset_t *m) {
    for (int i = 0; i < m->nf; i++) {
        const field_t *f = &m->f[i];
        if (!strcmp(f->value, f->orig)) continue;
        if (!strcmp(f->type, "bool"))
            return strf("%s  %s › %s", f->label, f->orig[0] == '1' ? "ON" : "OFF", f->value[0] == '1' ? "ON" : "OFF");
        return strf("%s  %s › %s", f->label, f->orig, f->value);
    }
    return "";
}

static int app_of(const char *mod, int kind) {
    for (int i = 0; i < g_napps; i++)
        if (!strcmp(g_apps[i].mod, mod) && (kind < 0 || g_apps[i].kind == kind)) return i;
    return -1;
}

static int mod_of(const char *id) {
    for (int i = 0; i < g_nmods; i++) if (!strcmp(g_mods[i].id, id)) return i;
    return -1;
}

/* the first two values, with their labels on the Settings list, bare on a Home row */
static void mod_preview(const modset_t *m, int labels, char *out, size_t n) {
    out[0] = 0;
    for (int i = 0; i < m->nf && i < 2; i++) {
        const field_t *f = &m->f[i];
        char v[TXT];
        if (!strcmp(f->type, "bool")) snprintf(v, sizeof v, "%s", f->value[0] == '1' ? "on" : "off");
        else if (!strcmp(f->type, "int"))
            snprintf(v, sizeof v, "%s%s%s", f->value, *f->unit && strcmp(f->unit, "%") ? " " : "", f->unit);
        else snprintf(v, sizeof v, "%s", f->value);
        size_t l = strlen(out);
        snprintf(out + l, n - l, "%s%s%s%s", *out ? "  ·  " : "", labels ? f->label : "", labels ? " " : "", v);
    }
}

static field_t *cycle_field(const home_t *h) {
    int m = *h->cycle ? mod_of(h->id) : -1;
    for (int i = 0; m >= 0 && i < g_mods[m].nf; i++)
        if (!strcmp(g_mods[m].f[i].key, h->cycle) && g_mods[m].f[i].nopt) return &g_mods[m].f[i];
    return NULL;
}

/* what a Home row says: a switch on its way, the mod's live status, its idle text, or what its entries
 * and settings offer */
static const char *home_value(const home_t *h, const app_t *toggle, const app_t *app, int m) {
    if (toggle && toggle->want >= 0) return toggle->want ? "Starting…" : "Stopping…";
    if (h->live) return *h->st.detail ? strf("%s  ·  %s", h->st.value, h->st.detail) : strf("%s", h->st.value);
    if (toggle && toggle_on(toggle)) return "On";
    if (*h->idle) return *h->hint ? strf("%s  ·  %s", h->idle, h->hint) : h->idle;
    if (toggle) return "Off";
    if (app) return *app->subtitle ? app->subtitle : "Open";
    if (m >= 0) {
        char preview[160];
        mod_preview(&g_mods[m], 0, preview, sizeof preview);
        if (*preview) return strf("%s", preview);
    }
    return "Settings";
}

static void build_home(frame_t *f) {
    int cards = 0;
    for (int i = 0; i < g_nhome && cards < TG_HOME_CARDS; i++) {
        const home_t *h = &g_home[i];
        if (!h->card) continue;
        cards++;
        add(f, R_NONE, 0, (tg_ui_item){ .label = h->label, .kind = TG_ITEM_HERO, .icon = home_icon(h),
                                       .value = h->live ? h->st.value : h->idle,
                                       .detail = h->live ? h->st.detail : h->hint,
                                       .dot = TONE_DOT[h->live ? h->st.tone : TG_TONE_GREY],
                                       .tag = h->live && *h->st.tag ? h->st.tag : NULL,
                                       .level = h->live ? h->st.level : 0 });
    }

    add(f, R_NONE, 0, (tg_ui_item){ .label = "MODS", .kind = TG_ITEM_HEADER });
    g_home_seed = f->n;
    for (int i = 0; i < g_nhome && i < TG_HOME_MODS; i++) {
        const home_t *h = &g_home[i];
        int t = app_of(h->id, APP_TOGGLE), a = app_of(h->id, APP_APP), m = mod_of(h->id);
        app_t *toggle = t >= 0 ? &g_apps[t] : NULL;
        const field_t *cy = cycle_field(h);
        add(f, R_HOME, i, (tg_ui_item){
            .label = h->label, .kind = TG_ITEM_LIVE, .icon = home_icon(h), .level = h->live ? h->st.level : 0,
            .value = home_value(h, toggle, a >= 0 ? &g_apps[a] : NULL, m),
            .dot = toggle && toggle->want >= 0 ? TG_UI_DOT_AMBER : h->live ? TONE_DOT[h->st.tone] : *h->idle ? TG_UI_DOT_GREY : 0,
            .sw = toggle ? (toggle->want >= 0 ? toggle->want : toggle_on(toggle)) : -1,
            .keys = cy ? strf("OK  open   ·   ‹ ›  %s", cy->label) : NULL });
    }
    if (g_nhome > TG_HOME_MODS) {
        int more = g_nhome - TG_HOME_MODS;
        add(f, R_NONE, 0, (tg_ui_item){ .label = strf("%d more mod%s in Settings", more, more == 1 ? "" : "s"),
                                       .kind = TG_ITEM_NOTE });
    }
    if (!g_nhome)
        add(f, R_NONE, 0, (tg_ui_item){ .label = "No mods yet", .detail = "Install mods to see them here",
                                       .kind = TG_ITEM_TEXT });

    home_conns();
    int devices = 0, watching = 0;
    for (int i = 0; i < g_nconn; i++) {
        devices += g_conn[i].device;
        watching += g_conn[i].viewer;
    }
    add(f, R_NONE, 0, (tg_ui_item){ .label = strf("DEVICES & VIEWERS  ·  %d device%s  ·  %d watching%s", devices,
                                                  devices == 1 ? "" : "s", watching,
                                                  g_nconn > TG_HOME_DEVICES ? strf("  ·  +%d more", g_nconn - TG_HOME_DEVICES) : ""),
                                   .kind = TG_ITEM_HEADER });
    if (!g_nconn)
        add(f, R_NONE, 0, (tg_ui_item){ .label = "Nothing connected yet", .kind = TG_ITEM_NOTE });
    for (int i = 0; i < g_nconn && i < TG_HOME_DEVICES; i++) {
        conn_t *c = &g_conn[i];
        add(f, R_NONE, 0, (tg_ui_item){ .label = c->addr, .kind = TG_ITEM_ROW, .h = 36,
                                       .value = *c->name ? c->name : c->viewer ? "a PC or phone" : "a device",
                                       .icon = c->viewer ? TG_ICON_CAST : TG_ICON_PERSON,
                                       .dot = c->viewer ? TG_UI_DOT_GREEN : TG_UI_DOT_BLUE,
                                       .tag = c->viewer ? (*c->what ? c->what : "watching") : NULL });
    }
    add(f, R_NONE, 0, (tg_ui_item){ .label = "RECENT ERRORS", .kind = TG_ITEM_HEADER });
    if (!g_nerr)
        add(f, R_NONE, 0, (tg_ui_item){ .label = "No errors in the log", .kind = TG_ITEM_NOTE });
    for (int i = 0; i < g_nerr; i++)
        add(f, R_ERR, i, (tg_ui_item){ .label = g_err_text[i], .value = *g_err_time[i] ? g_err_time[i] : NULL,
                                      .kind = TG_ITEM_ALERT, .pos = 2 });
}

/* Left/Right on a Home row with a cycle: the next option, saved at once, then the entry that applies it */
static const char *home_cycle(const home_t *h, int dir) {
    field_t *fd = cycle_field(h);
    if (!fd) return NULL;
    char v[TGC_CFG_VALUE];
    if (tgc_cfg_get(h->id, fd->key, v, sizeof v) >= 0) copy(fd->value, v);
    change(fd, dir);
    const char *key = fd->key, *value = fd->value;
    if (tgc_cfg_set(h->id, 1, &key, &value, NULL, NULL, 0) < 0) {
        tgc_log('E', "settings", "cannot save %s %s: %s", h->id, fd->key, strerror(errno));
        copy(fd->value, fd->orig);
        return "Not saved";
    }
    copy(fd->orig, fd->value);
    if (*h->cycle_entry) launch_id(h->cycle_entry);
    return strf("%s  %s", fd->label, fd->value);
}

static void build_apps(frame_t *f) {
    add(f, R_NONE, 0, (tg_ui_item){ .label = "APPS & CONTROLS", .kind = TG_ITEM_HEADER });
    if (!g_napps) {
        add(f, R_NONE, 0, (tg_ui_item){ .label = "No apps yet", .detail = "Mods with menu entries appear here", .kind = TG_ITEM_TEXT });
        return;
    }
    for (int i = 0; i < g_napps; i++) {
        app_t *a = &g_apps[i];
        if (a->kind == APP_TOGGLE) {
            int on = a->want >= 0 ? a->want : toggle_on(a);
            add(f, R_APP, i, (tg_ui_item){ .label = a->label, .kind = TG_ITEM_TOGGLE, .value = on ? "1" : "0",
                                          .detail = a->want >= 0 ? (a->want ? "Starting…" : "Stopping…")
                                                                 : (*a->subtitle ? a->subtitle : NULL),
                                          .dot = a->want >= 0 ? TG_UI_DOT_AMBER : 0 });
        } else {
            add(f, R_APP, i, (tg_ui_item){ .label = a->label, .detail = *a->subtitle ? a->subtitle : NULL,
                                          .kind = a->kind == APP_ACTION ? TG_ITEM_ACTION : TG_ITEM_SUBMENU,
                                          .tag = a->kind == APP_ACTION ? "action" : NULL });
        }
    }
}

static void build_mods(frame_t *f) {
    add(f, R_NONE, 0, (tg_ui_item){ .label = "MOD SETTINGS", .kind = TG_ITEM_HEADER });
    if (!g_nmods) {
        add(f, R_NONE, 0, (tg_ui_item){ .label = "No settings", .detail = "No installed mod has a settings schema", .kind = TG_ITEM_TEXT });
        return;
    }
    for (int i = 0; i < g_nmods; i++) {
        modset_t *m = &g_mods[i];
        char preview[160];
        int live = 0, changed = 0;
        for (int j = 0; j < m->nf; j++) live += m->f[j].live != 0;
        for (int j = 0; j < m->nf; j++) changed += strcmp(m->f[j].value, m->f[j].orig) != 0;
        mod_preview(m, 1, preview, sizeof preview);
        add(f, R_MOD, i, (tg_ui_item){ .label = m->name, .detail = strf("%s", preview), .value = strf("%d", m->nf),
                                      .kind = TG_ITEM_SUBMENU, .tag = changed ? "edited" : live ? "live" : NULL });
    }
    add(f, R_NONE, 0, (tg_ui_item){ .label = "Values are written when you press Apply", .kind = TG_ITEM_TEXT });
}

static void build_system(frame_t *f) {
    static const struct { const char *label, *detail; int danger; } acts[ACTIONS] = {
        { "Reboot goggles", "The mods start again when the session is back", 1 },
        { "Stop mods", "Until the next power-on; settings stay", 0 },
        { "Turn tinkerglass off", "Also at power-on, until you turn it on from the PC", 1 },
    };
    add(f, R_NONE, 0, (tg_ui_item){ .label = "POWER & SESSION", .kind = TG_ITEM_HEADER });
    for (int i = 0; i < ACTIONS; i++)
        add(f, R_ACT, i, (tg_ui_item){ .label = acts[i].label, .detail = acts[i].detail,
                                      .kind = TG_ITEM_ACTION, .danger = acts[i].danger });
    add(f, R_NONE, 0, (tg_ui_item){ .label = "Stop keeps the installed mods and their settings", .kind = TG_ITEM_TEXT });
}

static void build_page(frame_t *f, modset_t *m, int *sel) {
    for (int i = 0; i < m->nf; i++) {
        field_t *fd = &m->f[i];
        int edited = strcmp(fd->value, fd->orig) != 0;
        int kind, nopt = field_nopt(fd);
        if (!strcmp(fd->type, "bool")) kind = TG_ITEM_TOGGLE;
        else if (nopt > 6) kind = TG_ITEM_PICKER;
        else if (nopt >= 2) kind = TG_ITEM_CHOICE;
        else kind = TG_ITEM_SLIDER;
        tg_ui_item it = { .label = fd->label, .kind = kind, .tag = edited ? "edited" : fd->live ? "live" : NULL };
        if (kind == TG_ITEM_SLIDER) {
            shown_value(fd);
            it.value = fd->shown;
            it.pos = atoi(fd->value);
            it.min = fd->min;
            it.max = fd->max;
        } else if (kind == TG_ITEM_TOGGLE) {
            it.value = fd->value[0] == '1' ? "1" : "0";
        } else {
            it.value = fd->value;
        }
        add(f, R_FIELD, i, it);
    }
    int n = mod_changes(m);
    add(f, R_APPLY, 0, (tg_ui_item){ .label = n ? "Apply changes" : "No unsaved changes", .value = n ? strf("%d", n) : NULL,
                                    .detail = change_preview(m), .kind = TG_ITEM_BAR });
    if (*sel < 0 || *sel >= f->n) *sel = 0;
}

static char g_log_text[LOG_LINES][168];
static char g_log_time[LOG_LINES][12];
static int g_log_lvl[LOG_LINES];
static int g_nlog;
static char g_log_comp[24][32];
static int g_ncomp;
static int g_src, g_lvl, g_modf;
static int g_logs_first;

static int log_line_app(const char *line) {
    return strlen(line) > 26 && line[4] == '-' && line[7] == '-' && line[10] == 'T' && line[24] == ' ';
}

/* a line of tinkerglass.log ("<time> <level> <component>[<pid>] <text>") or of a mod's own log
 * ("[<number> ]<text>", its level guessed from the words) */
static const char *log_parse(const char *l, int *lv, char time[12], char comp[32]) {
    const char *msg = l;
    time[0] = comp[0] = 0;
    if (!log_line_app(l)) {
        *lv = strstr(l, "error") || strstr(l, "fail") || strstr(l, "refus") || strstr(l, "cannot") ? 2
            : strstr(l, "warn") || strstr(l, "weak") || strstr(l, "stale") || strstr(l, "retry") ? 1 : 0;
        size_t digits = strspn(l, "0123456789");
        return digits && l[digits] == ' ' ? l + digits + 1 : l;
    }
    memcpy(time, l + 11, 8);
    time[8] = 0;
    const char *t = l + 24;
    while (*t == ' ') t++;
    *lv = *t == 'E' ? 2 : *t == 'W' ? 1 : 0;
    t++;
    while (*t == ' ') t++;
    const char *br = strchr(t, '[');
    if (br) {
        size_t cl = (size_t)(br - t);
        if (cl >= 32) cl = 31;
        memcpy(comp, t, cl);
        comp[cl] = 0;
        const char *e = strchr(br, ']');
        if (e) msg = e + 1;
        while (*msg == ' ') msg++;
    }
    return msg;
}

static int log_lines(int src, char *raw, size_t n, char **line, int max) {
    if (src >= g_nsources || read_tail(g_sources[src].path, raw, n) <= 0) return 0;
    int nl = 0;
    char *save = NULL;
    for (char *l = strtok_r(raw, "\n", &save); l && nl < max; l = strtok_r(NULL, "\n", &save)) line[nl++] = l;
    return nl;
}

static void logs_load(void) {
    static char raw[32768];
    char *line[512];
    int nl = log_lines(g_src, raw, sizeof raw, line, 512);
    g_nlog = 0;
    g_ncomp = 0;
    for (int i = 0; i < nl && g_src == 0; i++) {
        char time[12], comp[32];
        int lv;
        log_parse(line[i], &lv, time, comp);
        int seen = 0;
        for (int j = 0; j < g_ncomp; j++) seen |= !strcmp(g_log_comp[j], comp);
        if (!seen && *comp && g_ncomp < 24) snprintf(g_log_comp[g_ncomp++], 32, "%s", comp);
    }
    for (int i = nl - 1; i >= 0 && g_nlog < LOG_LINES; i--) {
        char time[12], comp[32];
        int lv;
        if (!*line[i]) continue;
        const char *msg = log_parse(line[i], &lv, time, comp);
        if (lv < g_lvl) continue;
        if (g_src == 0 && g_modf > 0 && strcmp(comp, g_log_comp[g_modf - 1])) continue;
        snprintf(g_log_text[g_nlog], sizeof g_log_text[0], "%s", msg);
        snprintf(g_log_time[g_nlog], sizeof g_log_time[0], "%s", time);
        g_log_lvl[g_nlog] = lv;
        g_nlog++;
    }
    if (g_src != 0) g_modf = 0;
}

static const char *const LEVEL_NAMES[] = { "All levels", "Warnings + errors", "Errors" };

/* the dot on the Logs category and the newest lines on Home: any error in the recent tail
 * of every source, not only the source the Logs screen happens to show */
static int tail_scan(void) {
    static char raw[32768];
    struct err { int src; char time[12], comp[32], msg[152]; } e[8];
    int ne = 0;
    g_error_total = 0;
    g_nerr = 0;
    for (int src = 0; src < g_nsources; src++) {
        char *line[512];
        int nl = log_lines(src, raw, sizeof raw, line, 512);
        for (int i = nl - 1; i >= 0; i--) {
            char time[12], comp[32];
            int lv;
            if (!*line[i]) continue;
            const char *msg = log_parse(line[i], &lv, time, comp);
            if (lv != 2) continue;
            g_error_total++;
            if (ne >= 8) continue;
            e[ne].src = src;
            snprintf(e[ne].time, sizeof e[ne].time, "%s", time);
            snprintf(e[ne].comp, sizeof e[ne].comp, "%s", comp);
            snprintf(e[ne].msg, sizeof e[ne].msg, "%s", msg);
            ne++;
        }
    }
    for (int i = 0; i < ne; i++)
        for (int j = i + 1; j < ne; j++) {
            int nj = *e[j].time && (!*e[i].time || strcmp(e[j].time, e[i].time) > 0);
            if (nj) { struct err t = e[i]; e[i] = e[j]; e[j] = t; }
        }
    for (int i = 0; i < ne && g_nerr < TG_HOME_ERRORS; i++) {
        g_err_src[g_nerr] = e[i].src;
        snprintf(g_err_time[g_nerr], sizeof g_err_time[0], "%s", e[i].time);
        snprintf(g_err_text[g_nerr], sizeof g_err_text[0], "%s%s%s", e[i].comp,
                 *e[i].comp ? "  ·  " : "", e[i].msg);
        g_nerr++;
    }
    return g_error_total;
}

static void build_logs(frame_t *f) {
    logs_load();
    for (int i = 0; i < g_nsources; i++)
        add(f, R_SRC, i, (tg_ui_item){ .label = g_sources[i].label, .kind = TG_ITEM_SEGMENT,
                                       .value = i == g_src ? "1" : "0" });
    add(f, R_LVL, 0, (tg_ui_item){ .label = LEVEL_NAMES[g_lvl], .kind = TG_ITEM_FILTER });
    if (g_src == 0)
        add(f, R_MODF, 0, (tg_ui_item){ .label = g_modf > 0 ? g_log_comp[g_modf - 1] : "All mods",
                                       .kind = TG_ITEM_FILTER });
    add(f, R_NONE, 0, (tg_ui_item){ .label = strf("%d LINE%s, NEWEST FIRST", g_nlog, g_nlog == 1 ? "" : "S"),
                                   .kind = TG_ITEM_HEADER });
    g_logs_first = f->n;
    if (!g_nlog)
        add(f, R_NONE, 0, (tg_ui_item){ .label = "No lines", .detail = "Nothing matches this filter", .kind = TG_ITEM_TEXT });
    for (int i = 0; i < g_nlog; i++)
        add(f, R_NONE, 0, (tg_ui_item){ .label = g_log_text[i], .value = *g_log_time[i] ? g_log_time[i] : NULL,
                                       .kind = TG_ITEM_LOG, .pos = g_log_lvl[i] });
}

static void log_filter_step(int what, int dir) {
    if (what == R_SRC) g_src = (g_src + dir + g_nsources) % g_nsources;
    else if (what == R_LVL) g_lvl = (g_lvl + dir + 3) % 3;
    else if (what == R_MODF) g_modf = (g_modf + dir + g_ncomp + 1) % (g_ncomp + 1);
    logs_load();
}

static void build_tabs(tg_ui_tab *tabs) {
    tabs[TAB_HOME] = (tg_ui_tab){ .label = "Home", .icon = TG_ICON_HOME };
    tabs[TAB_APPS] = (tg_ui_tab){ .label = "Apps", .icon = TG_ICON_APPS, .value = g_napps ? strf("%d", g_napps) : NULL };
    tabs[TAB_MODS] = (tg_ui_tab){ .label = "Settings", .icon = TG_ICON_SETTINGS, .value = g_nmods ? strf("%d", g_nmods) : NULL };
    tabs[TAB_LOGS] = (tg_ui_tab){ .label = "Logs", .icon = TG_ICON_LOGS, .dot = g_error_total ? TG_UI_DOT_RED : 0,
                                  .value = g_error_total ? strf("%d", g_error_total) : NULL };
    tabs[TAB_SYSTEM] = (tg_ui_tab){ .label = "System", .icon = TG_ICON_SYSTEM };
}

static int remember_load(int *tab, int *focus, int sel[NTABS]) {
    char p[TGC_PATH_MAX], b[128] = "";
    tgc_join(p, sizeof p, TG_PATH_RUN, TG_FILE_SETTINGS_REMEMBER);
    *tab = TAB_HOME;
    *focus = 1;
    for (int i = 0; i < NTABS; i++) sel[i] = 0;
    if (tgc_read(p, b, sizeof b) <= 0) return 0;
    int t, f, s[NTABS];
    if (sscanf(b, "%d %d %d %d %d %d %d", &t, &f, &s[0], &s[1], &s[2], &s[3], &s[4]) != 2 + NTABS) return 0;
    if (t < 0 || t >= NTABS || f < 0 || f > 1) return 0;
    *tab = t;
    *focus = f;
    for (int i = 0; i < NTABS; i++) sel[i] = s[i];
    return 1;
}

static void remember_save(int tab, int focus, const int sel[NTABS]) {
    char p[TGC_PATH_MAX];
    tgc_join(p, sizeof p, TG_PATH_RUN, TG_FILE_SETTINGS_REMEMBER);
    tgc_write_str(p, strf("%d %d %d %d %d %d %d\n", tab, focus, sel[0], sel[1], sel[2], sel[3], sel[4]));
}

static void open_page(int m, int *page, int *psel, int *dirty) {
    *page = m;
    *psel = 0;
    *dirty = 0;
    load_values(&g_mods[m]);
}

int main(void) {
    tgc_log('I', "settings", "start");
    snprintf(g_sources[0].label, sizeof g_sources[0].label, "Tinkerglass");
    tgc_join(g_sources[0].path, sizeof g_sources[0].path, TG_PATH_LOG, TG_FILE_LOG);
    g_nsources = 1;
    if (load_schema() < 0) tgc_log('W', "settings", "no settings file in the installed version");
    for (int i = 0; i < g_nmods; i++) load_values(&g_mods[i]);
    load_apps();
    home_load();
    int open_app = -1;

    tg_ui *ui = tg_ui_open_popup("settings");
    if (!ui) return 1;

    int tab, focus, page = -1;
    int sel[NTABS];
    int remembered = remember_load(&tab, &focus, sel);
    int psel = 0, dirty = 0, changed = 0, done = ACT_NONE, pending = 0;
    const char *note = NULL;
    logs_load();
    tail_scan();

    for (;;) {
        g_strn = 0;
        pending = 0;
        for (int i = 0; i < g_napps; i++) {
            app_t *a = &g_apps[i];
            if (a->kind != APP_TOGGLE) continue;
            int on = toggle_on(a);
            if (a->want >= 0 && (on == a->want || tgc_mono_ms() > a->until)) a->want = -1;
            if (a->want >= 0) pending = 1;
        }
        home_refresh();
        tail_scan();

        frame_t f = { 0 };
        tg_ui_tab tabs[NTABS];
        build_tabs(tabs);
        tg_ui_line live[TG_HOME_FOOTER];
        int nlive = 0;
        for (int i = 0; i < g_nhome && nlive < TG_HOME_FOOTER; i++) {
            const home_t *h = &g_home[i];
            if (!*h->footer) continue;
            live[nlive++] = (tg_ui_line){ .label = h->footer, .value = h->live ? h->st.shortv : h->idle,
                                          .dot = TONE_DOT[h->live ? h->st.tone : TG_TONE_GREY] };
        }

        tg_ui_head head = { 0 };
        int dim = 0;
        int *selp;
        if (page >= 0) {
            modset_t *m = &g_mods[page];
            build_page(&f, m, &psel);
            selp = &psel;
            int n = mod_changes(m), live = 0;
            for (int i = 0; i < m->nf; i++) live += m->f[i].live != 0;
            dirty = n > 0;
            head.crumb = strf("Settings  ›  %s", m->name);
            head.title = m->name;
            head.subtitle = strf("%d setting%s  ·  %d live", m->nf, m->nf == 1 ? "" : "s", live);
            head.status = n ? strf("%d unsaved", n) : "Saved";
            head.note = note;
            dim = 1;
            tab = TAB_MODS;
        } else {
            selp = &sel[tab];
            head.crumb = "TINKERGLASS";
            head.note = note;
            switch (tab) {
            case TAB_HOME: {
                char up[32], data[32];
                uptime_text(up, sizeof up);
                storage_text(data, sizeof data);
                build_home(&f);
                head.title = "Home";
                head.subtitle = "Mods, connections and the last errors";
                head.status = *up && *data ? strf("%s  ·  %s", up, data) : *up ? up : *data ? data : NULL;
                break;
            }
            case TAB_APPS:
                build_apps(&f);
                head.title = "Apps";
                head.subtitle = "Toggles and screens from your mods";
                head.status = g_napps ? strf("%d entr%s", g_napps, g_napps == 1 ? "y" : "ies") : NULL;
                break;
            case TAB_MODS: {
                int total = 0;
                for (int i = 0; i < g_nmods; i++) total += g_mods[i].nf;
                build_mods(&f);
                head.title = "Mod settings";
                head.subtitle = strf("%d mod%s  ·  %d settings", g_nmods, g_nmods == 1 ? "" : "s", total);
                head.status = "Apply to save";
                break;
            }
            case TAB_LOGS:
                build_logs(&f);
                head.title = "Logs";
                head.subtitle = "Newest first; scroll with Up/Down";
                head.status = strf("%d line%s", g_nlog, g_nlog == 1 ? "" : "s");
                break;
            default:
                build_system(&f);
                head.title = "System";
                head.subtitle = "Reboot, stop the mods or turn off";
                break;
            }
        }
        if (!g_seeded) {
            if (!remembered && page < 0 && tab == TAB_HOME && g_home_seed < f.n) sel[TAB_HOME] = g_home_seed;
            g_seeded = 1;
        }
        *selp = tg_ui_move(f.it, f.n, *selp, 0);
        tg_ui_screen sc = { .tabs = tabs, .ntabs = NTABS, .tab = tab, .focus = page >= 0 ? 1 : focus,
                            .dim_rail = dim, .head = head, .live = live, .nlive = nlive,
                            .items = f.it, .n = f.n, .sel = *selp,
                            .hint = page >= 0 ? (dirty ? "UP/DOWN  move   ·   Back  apply & leave"
                                                      : "UP/DOWN  move   ·   Back  settings")
                                 : "Left  categories   ·   Back  close" };
        tg_ui_pane(ui, &sc);
        tg_ui_present(ui);

        int k = tg_ui_key(ui, note ? NOTE_MS : page >= 0 ? -1 : pending ? PENDING_MS : REFRESH_MS);
        note = NULL;
        if (k == TG_UI_NONE) continue;
        if (k == TG_UI_EXIT) break;

        if (page >= 0) {
            modset_t *m = &g_mods[page];
            if (k == TG_UI_BACK) {
                if (dirty) {
                    int reload = 0;
                    if (save_mod(m, &reload) < 0) { note = "Not applied"; continue; }
                    changed |= reload;
                    dirty = 0;
                    note = "Applied";
                }
                page = -1;
                psel = 0;
                focus = 1;
                continue;
            }
            if (k == TG_UI_UP || k == TG_UI_DOWN) {
                psel = tg_ui_move(f.it, f.n, psel, k == TG_UI_UP ? -1 : 1);
                continue;
            }
            if (psel < 0 || psel >= f.n) continue;
            int what = f.what[psel], idx = f.idx[psel];
            if (k == TG_UI_LEFT || k == TG_UI_RIGHT) {
                if (what == R_FIELD) {
                    change(&m->f[idx], k == TG_UI_LEFT ? -1 : 1);
                    dirty = mod_changes(m) > 0;
                }
                continue;
            }
            if (k != TG_UI_OK) continue;
            if (what == R_APPLY) {
                int reload = 0;
                if (save_mod(m, &reload) < 0) note = "Not applied";
                else {
                    changed |= reload;
                    dirty = 0;
                    note = "Applied";
                }
                continue;
            }
            if (what != R_FIELD) continue;
            field_t *fd = &m->f[idx];
            int nopt = field_nopt(fd);
            if (nopt > 6) {
                const char *opts[MAX_OPTS];
                int cur = 0;
                for (int i = 0; i < nopt; i++) { opts[i] = fd->opt[i]; if (!strcmp(fd->opt[i], fd->value)) cur = i; }
                int to = tg_ui_dropdown(ui, fd->label, opts, nopt, cur);
                if (to == -2) break;
                if (to >= 0 && to != cur) copy(fd->value, fd->opt[to]);
            } else {
                change(fd, 1);
            }
            dirty = mod_changes(m) > 0;
            continue;
        }

        if (focus == 0) {
            if (k == TG_UI_UP || k == TG_UI_DOWN) {
                tab = (tab + (k == TG_UI_UP ? -1 : 1) + NTABS) % NTABS;
                if (tab == TAB_LOGS) logs_load();
            } else if (k == TG_UI_RIGHT || k == TG_UI_OK || k == TG_UI_LEFT) {
                focus = 1;
            } else if (k == TG_UI_BACK) break;
            continue;
        }
        if (k == TG_UI_BACK) break;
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
        int what = f.what[sel[tab]], idx = f.idx[sel[tab]];
        const home_t *h = what == R_HOME ? &g_home[idx] : NULL;
        int toggle = h ? app_of(h->id, APP_TOGGLE) : what == R_APP && g_apps[idx].kind == APP_TOGGLE ? idx : -1;
        if (k == TG_UI_LEFT || k == TG_UI_RIGHT) {
            int dir = k == TG_UI_LEFT ? -1 : 1;
            if (h && cycle_field(h)) note = home_cycle(h, dir);
            else if (toggle >= 0) toggle_app(&g_apps[toggle]);
            else if (what == R_SRC || what == R_LVL || what == R_MODF) log_filter_step(what, dir);
            else if (k == TG_UI_LEFT) focus = 0;
            continue;
        }
        if (k != TG_UI_OK) continue;
        if (h) {
            int a = app_of(h->id, APP_APP), act = app_of(h->id, APP_ACTION), m = mod_of(h->id);
            if (a >= 0) { open_app = a; break; }
            if (toggle >= 0) toggle_app(&g_apps[toggle]);
            else if (act >= 0) launch_id(g_apps[act].id);
            else if (m >= 0) open_page(m, &page, &psel, &dirty);
        } else if (what == R_APP) {
            app_t *a = &g_apps[idx];
            if (a->kind == APP_APP) { open_app = idx; break; }
            if (a->kind == APP_TOGGLE) toggle_app(a);
            else launch_id(a->id);
        } else if (what == R_ERR) {
            tab = TAB_LOGS;
            focus = 1;
            g_src = g_err_src[idx];
            g_lvl = 2;
            g_modf = 0;
            logs_load();
            sel[TAB_LOGS] = g_logs_first;
        } else if (what == R_MOD) {
            open_page(idx, &page, &psel, &dirty);
        } else if (what == R_SRC) {
            g_src = idx;
            logs_load();
        } else if (what == R_LVL) {
            int to = tg_ui_dropdown(ui, "Level", LEVEL_NAMES, 3, g_lvl);
            if (to == -2) break;
            if (to >= 0) { g_lvl = to; logs_load(); }
        } else if (what == R_MODF) {
            const char *opts[25];
            opts[0] = "All mods";
            for (int i = 0; i < g_ncomp; i++) opts[i + 1] = g_log_comp[i];
            int to = tg_ui_dropdown(ui, "Mod", opts, g_ncomp + 1, g_modf);
            if (to == -2) break;
            if (to >= 0) { g_modf = to; logs_load(); }
        } else if (what == R_ACT) {
            int act = idx, a;
            if (act == ACT_REBOOT)
                a = tg_ui_dialog(ui, "Reboot the goggles?", "The mods start again after the reboot.", "Reboot", "Cancel", 1);
            else if (act == ACT_STOP)
                a = tg_ui_dialog(ui, "Stop the mods?", "Until the next power-on. Settings stay.", "Stop", "Cancel", 0);
            else
                a = tg_ui_dialog(ui, "Turn tinkerglass off?", "Also at power-on, until you turn it on from the PC.", "Turn off", "Cancel", 1);
            if (a < 0) break;
            if (a != 1) continue;
            if (act == ACT_REBOOT) {
                if (tgc_power_request(0) == 0) done = ACT_REBOOT;
                else tgc_log('E', "settings", "cannot request the reboot: %s", strerror(errno));
            } else if (act == ACT_STOP) {
                if (request(TG_PATH_RUN, TG_FILE_STOP_REQ, "stop\n")) done = ACT_STOP;
            } else {
                if (request(TG_PATH_STATE, TG_FILE_DISABLED, "disabled\n")) done = ACT_OFF;
                if (request(TG_PATH_RUN, TG_FILE_STOP_REQ, "stop\n")) done = ACT_OFF;
            }
            if (done != ACT_NONE) break;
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
    remember_save(tab, page >= 0 ? 1 : focus, sel);
    tg_ui_close(ui);
    if (changed) {
        char p[TGC_PATH_MAX];
        tgc_join(p, sizeof p, TG_PATH_RUN, TG_FILE_RELOAD_REQ);
        tgc_write_str(p, "settings\n");
        tgc_log('I', "settings", "settings changed: reload requested");
    }
    if (open_app >= 0) launch_id(g_apps[open_app].id);
    return 0;
}
