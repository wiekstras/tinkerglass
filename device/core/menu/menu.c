/*
 * core.menu — entries in the goggles' More menu (based on natartos' menu framework, see NOTICE).
 *
 * Entries come from two places:
 *  - the `menu` file of the installed version, generated from the mods'
 *    manifests: one entry per line,
 *      <id>\t<priority>\t<label>\t<subtitle>\t<icon>\t<run>\t<args>[\t<kind>\t<state>]
 *    where icon and run are install-relative paths. A tap starts `run` with
 *    fork/exec (no shell), in its own session, without our LD_PRELOAD, with
 *    TG_MOD_ID / TG_RUN_DIR / TG_DATA_DIR / TG_CONFIG_FILE / TG_RUN_ROOT set.
 *    Only core entries go into the More menu (the console's Apps lists the others), and
 *    no hidden one;
 *  - the "menu" service (tg_menu_api) for entries with a C callback.
 *
 * Launch requests (tg_request.h, contract files.launch): a line "<entry id or mod id> [extra
 * args...]" starts that entry's app exactly as a tap does (same environment, same SELinux domain
 * as the UI), with the extra args after the entry's own. The console, tgd, core.link and
 * `tg dev open` use them instead of starting apps from the ADB shell, whose domain and
 * environment differ.
 *
 * Order: our entries first (by priority), then DJI's own: the stock Reload runs on data that
 * reports no items, then we add ours and the stock items in that order.
 * Injection: PLT interposition of
 * MxBindableAbstractMenu_Reload; for the More menu, items are cloned from the
 * last stock item and added with AddItemFromData. Postreload is resolved by
 * name (MxBindableAbstractMenu_Postreload), not through vtable slot 58.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "tg.h"
#include "tg_request.h"

TG_MOD("core.menu");

#define MAX_SLOTS TG_LIMIT_MENU_ENTRIES   /* core.settings' Apps lists as many: every entry stays launchable */
#define MAX_ARGS 16

typedef void (*reload_fn)(void *self);
typedef void (*add_item_fn)(void *self, void *itemdata);
typedef void (*set_noi_fn)(void *, int);
typedef void (*postreload_fn)(void *self);
typedef void *(*new_str_fn)(const char *ascii);
typedef struct { int x, y; } XPoint;
typedef struct { int x1, y1, x2, y2; } XRect;
typedef void *(*create_bmp_fn)(int format, XPoint size, XPoint delay, int frames);
typedef void *(*lock_bmp_fn)(void *bmp, int frame, XRect area, int rd, int wr);
typedef void (*unlock_bmp_fn)(void *lock);
typedef void *(*new_obj_fn)(void *vmt, int dummy);
#define EW_FMT_RGBA 0

static const tg_host *H;
static reload_fn g_orig_reload;
static void *g_more_menu_vmt;
static add_item_fn g_add_item;
static set_noi_fn g_set_noi;
static postreload_fn g_postreload;
static new_str_fn g_new_str;
static create_bmp_fn g_create_bmp;
static lock_bmp_fn g_lock_bmp;
static unlock_bmp_fn g_unlock_bmp;
static new_obj_fn g_new_obj;
static void *g_vmt_res_bmp;

typedef struct {
    char id[64], label[64], subtitle[96], icon[256], run[256];
    char args[MAX_ARGS][64];
    int nargs, hidden;
    char mod[64];
    void (*on_select)(void *);
    void *ctx;
    int priority;
    unsigned char item_data[256] __attribute__((aligned(8)));
    unsigned char act_data[64] __attribute__((aligned(8)));
} slot_t;

static slot_t g_slots[MAX_SLOTS];
static int g_nslots;
static unsigned char g_icon_buf[256 * 256 * 4] __attribute__((aligned(8)));
static char **g_app_env;

/* ---- registry ------------------------------------------------------------- */

static void sort_slots(void) {
    for (int i = 1; i < g_nslots; i++) {
        slot_t tmp = g_slots[i];
        int j = i;
        while (j > 0 && g_slots[j - 1].priority > tmp.priority) { g_slots[j] = g_slots[j - 1]; j--; }
        g_slots[j] = tmp;
    }
}

static slot_t *slot_for(const char *id) {
    for (int i = 0; i < g_nslots; i++)
        if (!strcmp(g_slots[i].id, id)) return &g_slots[i];
    if (g_nslots >= MAX_SLOTS) { TG_LOG(H, TG_WARN, "menu full, %s dropped", id); return NULL; }
    slot_t *s = &g_slots[g_nslots++];
    memset(s, 0, sizeof *s);
    snprintf(s->id, sizeof s->id, "%s", id);
    return s;
}

static int api_add(const tg_menu_item *it) {
    if (!it || !it->id || !it->label || !it->on_select) return -1;
    slot_t *s = slot_for(it->id);
    if (!s) return -1;
    snprintf(s->label, sizeof s->label, "%s", it->label);
    snprintf(s->subtitle, sizeof s->subtitle, "%s", it->subtitle ? it->subtitle : "");
    snprintf(s->icon, sizeof s->icon, "%s", it->icon_path ? it->icon_path : "");
    s->run[0] = 0;
    s->hidden = 0;
    s->on_select = it->on_select;
    s->ctx = it->ctx;
    s->priority = it->priority;
    sort_slots();
    return 0;
}

static int api_remove(const char *id) {
    for (int i = 0; i < g_nslots; i++) {
        if (strcmp(g_slots[i].id, id)) continue;
        memmove(&g_slots[i], &g_slots[i + 1], (size_t)(g_nslots - i - 1) * sizeof(slot_t));
        g_nslots--;
        return 0;
    }
    return -1;
}

static const tg_menu_api g_api = { api_add, api_remove };

/* One line of the menu file: 1 added, 0 malformed (logged), -1 the menu is full. */
static int add_menu_line(char *line) {
    char *field[7], *p = line;
    int nf = 0;
    /* strsep keeps empty fields (subtitle/icon may be empty) */
    while (nf < 7 && (field[nf] = strsep(&p, "\t"))) nf++;
    if (nf < 7 || !field[0][0] || !field[2][0] || !field[5][0] || strstr(field[5], "..")) {
        if (line[0]) TG_LOG(H, TG_WARN, "menu: bad line skipped");
        return 0;
    }
    slot_t *s = slot_for(field[0]);
    if (!s) return -1;
    s->priority = atoi(field[1]);
    snprintf(s->label, sizeof s->label, "%s", field[2]);
    snprintf(s->subtitle, sizeof s->subtitle, "%s", field[3]);
    if (field[4][0]) snprintf(s->icon, sizeof s->icon, "%s/%s", TG_PATH_CURRENT, field[4]);
    snprintf(s->run, sizeof s->run, "%s/%s", TG_PATH_CURRENT, field[5]);
    /* mod id: the part of the entry id before the last '.' */
    snprintf(s->mod, sizeof s->mod, "%s", field[0]);
    char *dot = strrchr(s->mod, '.');
    if (dot) *dot = 0;
    s->nargs = 0;
    char *as = NULL;
    for (char *a = strtok_r(field[6], " ", &as); a && s->nargs < MAX_ARGS; a = strtok_r(NULL, " ", &as))
        snprintf(s->args[s->nargs++], sizeof s->args[0], "%s", a);
    const char *kind = p ? strsep(&p, "\t") : NULL;
    s->hidden = kind && !strcmp(kind, "hidden");   /* only for launch requests */
    return 1;
}

/* Parse the generated menu file. Malformed lines are skipped and logged. */
static void load_menu_file(void) {
    char path[300];
    snprintf(path, sizeof path, "%s/%s", TG_PATH_CURRENT, TG_FILE_MENU);
    FILE *f = fopen(path, "re");
    if (!f) return;
    char line[1024];
    int n = 0, r = 0;
    while (r >= 0 && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\n")] = 0;
        r = add_menu_line(line);
        n += r > 0;
    }
    fclose(f);
    sort_slots();
    TG_LOG(H, TG_INFO, "%d menu entr%s from manifests", n, n == 1 ? "y" : "ies");
}

/* the More menu shows core entries (mods' are in the console's Apps), none hidden */
static int in_more_menu(const slot_t *s) {
    return !s->hidden && (!s->run[0] || !strncmp(s->mod, "core.", 5));
}

/* ---- launching apps ------------------------------------------------------- */

/* Environment for apps: ours minus LD_PRELOAD and TG_*, built once. */
static void build_app_env(void) {
    extern char **environ;
    int n = 0;
    while (environ[n]) n++;
    g_app_env = calloc((size_t)n + 1, sizeof(char *));
    if (!g_app_env) return;
    int k = 0;
    for (int i = 0; i < n; i++)
        if (strncmp(environ[i], "LD_PRELOAD=", 11) && strncmp(environ[i], "TG_", 3)) g_app_env[k++] = environ[i];
}

static void launch(const slot_t *s) {
    char run_dir[256], data_dir[256], cfg[256];
    H->path(TG_PATH_KIND_RUN, s->mod, run_dir, sizeof run_dir);
    H->path(TG_PATH_KIND_DATA, s->mod, data_dir, sizeof data_dir);
    H->path(TG_PATH_KIND_CONFIG, s->mod, cfg, sizeof cfg);
    char e_mod[96], e_run[300], e_data[300], e_cfg[300], e_root[300];
    snprintf(e_mod, sizeof e_mod, "TG_MOD_ID=%s", s->mod);
    snprintf(e_run, sizeof e_run, "TG_RUN_DIR=%s", run_dir);
    snprintf(e_data, sizeof e_data, "TG_DATA_DIR=%s", data_dir);
    snprintf(e_cfg, sizeof e_cfg, "TG_CONFIG_FILE=%s", cfg);
    snprintf(e_root, sizeof e_root, "TG_RUN_ROOT=%s", TG_PATH_RUN);

    int nbase = 0;
    while (g_app_env && g_app_env[nbase]) nbase++;
    char **envp = calloc((size_t)nbase + 6, sizeof(char *));
    char *argv[MAX_ARGS + 2];
    if (!envp) return;
    for (int i = 0; i < nbase; i++) envp[i] = g_app_env[i];
    envp[nbase] = e_mod; envp[nbase + 1] = e_run; envp[nbase + 2] = e_data;
    envp[nbase + 3] = e_cfg; envp[nbase + 4] = e_root;
    argv[0] = (char *)s->run;
    for (int i = 0; i < s->nargs; i++) argv[i + 1] = (char *)s->args[i];
    argv[s->nargs + 1] = NULL;

    TG_LOG(H, TG_INFO, "starting %s", s->run);
    pid_t pid = fork();
    if (pid == 0) {
        /* child: double fork so the app is not our child; only exec-safe calls */
        if (fork() != 0) _exit(0);
        setsid();
        int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); }
        execve(s->run, argv, envp);
        _exit(127);
    }
    if (pid > 0) waitpid(pid, NULL, 0);
    else TG_LOG(H, TG_ERROR, "fork failed: %s", strerror(errno));
    free(envp);
}

static void on_tap(void *obj) {
    slot_t *s = obj;
    if (!s) return;
    TG_LOG(H, TG_INFO, "tap: %s", s->id);
    if (s->on_select) s->on_select(s->ctx);
    else if (s->run[0]) launch(s);
}

/* ---- launch requests ------------------------------------------------------ */

static char g_launch[300];   /* the requests' prefix: <run>/menu/launch- */

static void launch_request(char *line) {
    line[strcspn(line, "\r\n")] = 0;
    char *save = NULL, *name = strtok_r(line, " ", &save);
    if (!name) return;
    slot_t *s = NULL;
    for (int i = 0; i < g_nslots && !s; i++) if (!strcmp(g_slots[i].id, name)) s = &g_slots[i];
    for (int i = 0; i < g_nslots && !s; i++) if (!strcmp(g_slots[i].mod, name) && g_slots[i].run[0]) s = &g_slots[i];
    if (!s || !s->run[0]) { TG_LOG(H, TG_WARN, "launch request: no app entry \"%s\"", name); return; }
    static slot_t c;                 /* only this thread launches from requests */
    c = *s;
    for (char *a = strtok_r(NULL, " ", &save); a && c.nargs < MAX_ARGS; a = strtok_r(NULL, " ", &save))
        snprintf(c.args[c.nargs++], sizeof c.args[0], "%s", a);
    TG_LOG(H, TG_INFO, "launch request: %s (%d arg%s)", c.id, c.nargs, c.nargs == 1 ? "" : "s");
    launch(&c);
}

/* stale: requests from before this UI, dropped unread */
static void take_requests(int stale) {
    char paths[TG_REQUEST_MAX][TG_REQUEST_PATH];
    int n = tg_request_list(g_launch, paths, TG_REQUEST_MAX);
    for (int i = 0; i < n; i++) {
        char line[512];
        if (tg_request_take(paths[i], line, sizeof line) > 0 && !stale) launch_request(line);
    }
}

static void *launch_worker(void *arg) {
    (void)arg;
    for (;;) {
        usleep(100 * 1000);
        take_requests(0);
    }
    return NULL;
}

/* ---- icons (NC01: "NC01", u32 w, u32 h, RGBA) ----------------------------- */

static int load_icon(const char *path, int *w, int *h) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    unsigned char hdr[12];
    int ok = read(fd, hdr, 12) == 12 && !memcmp(hdr, "NC01", 4);
    int fw = hdr[4] | hdr[5] << 8 | hdr[6] << 16 | hdr[7] << 24;
    int fh = hdr[8] | hdr[9] << 8 | hdr[10] << 16 | hdr[11] << 24;
    if (!ok || fw < 1 || fw > 256 || fh < 1 || fh > 256) { close(fd); return 0; }
    long need = (long)fw * fh * 4, got = 0;
    while (got < need) {
        ssize_t r = read(fd, g_icon_buf + got, (size_t)(need - got));
        if (r <= 0) { close(fd); return 0; }
        got += r;
    }
    close(fd);
    *w = fw; *h = fh;
    return 1;
}

static void *make_icon(int w, int h, const unsigned char *src) {
    if (!g_create_bmp || !g_lock_bmp || !g_unlock_bmp) return NULL;
    XPoint sz = { w, h }, dl = { 0, 0 };
    void *raw = g_create_bmp(EW_FMT_RGBA, sz, dl, 1);
    if (!raw) return NULL;
    XRect area = { 0, 0, w, h };
    unsigned char *lk = g_lock_bmp(raw, 0, area, 0, 1);
    if (lk) {
        unsigned char *px = *(unsigned char **)lk;
        int pitch_x = *(int *)(lk + 8), pitch_y = *(int *)(lk + 12);
        if (px && pitch_x > 0 && pitch_y > 0)
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++) {
                    unsigned char *p = px + (long)y * pitch_y + (long)x * pitch_x;
                    if (src) {
                        const unsigned char *s = src + ((long)y * w + x) * 4;
                        p[0] = s[2]; p[1] = s[1]; p[2] = s[0]; p[3] = s[3];
                    } else {
                        int border = x < 2 || y < 2 || x >= w - 2 || y >= h - 2;
                        p[0] = p[1] = p[2] = border ? 255 : 128;
                        p[3] = 255;
                    }
                }
        g_unlock_bmp(lk);
    }
    if (g_new_obj && g_vmt_res_bmp) {     /* wrap the XBitmap in a ResourcesBitmap */
        unsigned char *o = g_new_obj(g_vmt_res_bmp, 0), *r = raw;
        if (o) {
            *(void **)(o + 40) = raw;
            *(int *)(o + 48) = *(int *)(r + 12);
            *(int *)(o + 52) = *(int *)(r + 20);
            memcpy(o + 56, r + 4, 8);
            o[65] = 1;
            return o;
        }
    }
    return raw;
}

/* ---- injection ------------------------------------------------------------ */

/* A copy of the menu data's vtable whose item count is 0, used while the stock Reload runs
 * (see MxBindableAbstractMenu_Reload): it clears the list and adds nothing. */
static void *g_fake_vmt[64];
static int zero_count(void *o) { (void)o; return 0; }

/* add_stock: DJI's own entries go in after ours (the stock Reload was run without them). */
static void inject(void *self, void *menudata, int add_stock) {
    if (!g_nslots || !g_add_item || !g_new_str) return;
    void **md_vmt = *(void ***)menudata;
    int (*get_count)(void *) = (int (*)(void *))md_vmt[11];
    void *(*get_item)(void *, int) = (void *(*)(void *, int))md_vmt[12];
    int cnt = get_count(menudata);
    if (cnt < 1) return;
    unsigned long *tmpl = get_item(menudata, cnt - 1);
    if (!tmpl) return;
    void *item0 = get_item(menudata, 0);
    void *stock_bmp = item0 ? (void *)((unsigned long *)item0)[5] : NULL;
    int iw = 0, ih = 0;
    if (stock_bmp) {
        iw = *(int *)((unsigned char *)stock_bmp + 56);
        ih = *(int *)((unsigned char *)stock_bmp + 60);
    }
    if (iw <= 0 || iw > 512 || ih <= 0 || ih > 512) { iw = 104; ih = 104; }

    for (int i = 0; i < g_nslots; i++) {
        slot_t *s = &g_slots[i];
        if (!in_more_menu(s)) continue;
        /* clone the template action; slot_obj → our slot, slot_fn → on_tap */
        if (tmpl[4]) memcpy(s->act_data, (void *)tmpl[4], 64);
        ((unsigned long *)s->act_data)[4] = (unsigned long)s;
        ((unsigned long *)s->act_data)[5] = (unsigned long)on_tap;
        void *name = g_new_str(s->label);              /* EW GC frees them */
        void *sub = s->subtitle[0] ? g_new_str(s->subtitle) : NULL;
        if (sub) ((unsigned long *)s->act_data)[6] = (unsigned long)sub;
        int w = 0, h = 0;
        void *icon = s->icon[0] && load_icon(s->icon, &w, &h) ? make_icon(w, h, g_icon_buf) : make_icon(iw, ih, NULL);
        memcpy(s->item_data, tmpl, 256);
        unsigned long *d = (unsigned long *)s->item_data;
        d[4] = (unsigned long)s->act_data;
        d[16] = (unsigned long)name;
        if (sub) d[17] = (unsigned long)sub;
        d[5] = (unsigned long)(icon ? icon : stock_bmp);
        g_add_item(self, s->item_data);
    }
    if (add_stock)
        for (int i = 0; i < cnt; i++) {
            void *it = get_item(menudata, i);
            if (it) g_add_item(self, it);       /* what the stock Reload does for each item */
        }
    if (g_set_noi) g_set_noi(self, 0);
    if (g_postreload) g_postreload(self);
}

__attribute__((visibility("default")))
void MxBindableAbstractMenu_Reload(void *self) {
    if (!g_orig_reload) g_orig_reload = (reload_fn)dlsym(RTLD_NEXT, "MxBindableAbstractMenu_Reload");
    if (!g_orig_reload) return;
    if (!g_more_menu_vmt || *(void **)self != g_more_menu_vmt) { g_orig_reload(self); return; }
    void *menudata = (void *)((unsigned long *)self)[73];
    if (menudata && g_nslots && g_add_item && g_new_str) {
        /* Our entries go above DJI's (Wireless Streaming comes last). The stock Reload clears
         * the list and then adds the data's items in order, so run it on data that reports no
         * items and add ours first, then the stock items. */
        void **real = *(void ***)menudata;
        memcpy(g_fake_vmt, real, sizeof g_fake_vmt);
        g_fake_vmt[11] = (void *)zero_count;
        *(void ***)menudata = g_fake_vmt;
        g_orig_reload(self);
        *(void ***)menudata = real;
        void *now = (void *)((unsigned long *)self)[73];
        if (now) inject(self, now, now == menudata);
        return;
    }
    g_orig_reload(self);
    if (menudata) inject(self, menudata, 0);
}

__attribute__((visibility("default")))
int tg_mod_init(const tg_host *host) {
    H = host;
    g_orig_reload = (reload_fn)dlsym(RTLD_NEXT, "MxBindableAbstractMenu_Reload");
    g_more_menu_vmt = dlsym(RTLD_DEFAULT, "__vmt_DuThemedControlsMoreMenu");
    g_add_item = (add_item_fn)dlsym(RTLD_DEFAULT, "MxBindableAbstractMenu_AddItemFromData");
    g_postreload = (postreload_fn)dlsym(RTLD_DEFAULT, "MxBindableAbstractMenu_Postreload");
    g_set_noi = (set_noi_fn)dlsym(RTLD_DEFAULT, "CoreVerticalList_OnSetNoOfItems");
    g_new_str = (new_str_fn)dlsym(RTLD_DEFAULT, "EwNewStringAnsi");
    g_create_bmp = (create_bmp_fn)dlsym(RTLD_DEFAULT, "EwCreateBitmap");
    g_lock_bmp = (lock_bmp_fn)dlsym(RTLD_DEFAULT, "EwLockBitmap");
    g_unlock_bmp = (unlock_bmp_fn)dlsym(RTLD_DEFAULT, "EwUnlockBitmap");
    g_new_obj = (new_obj_fn)dlsym(RTLD_DEFAULT, "EwNewObjectIndirect");
    g_vmt_res_bmp = dlsym(RTLD_DEFAULT, "__vmt_ResourcesBitmap");
    if (!g_more_menu_vmt || !g_add_item || !g_new_str)
        TG_LOG(H, TG_WARN, "EW menu symbols missing (vmt %p add %p); entries will not show",
               g_more_menu_vmt, (void *)g_add_item);
    if (!g_postreload) TG_LOG(H, TG_WARN, "Postreload not found; the list may not refresh");
    build_app_env();
    load_menu_file();
    H->service_register(TG_SERVICE_MENU, TG_MENU_VERSION, &g_api);

    char run[256];
    if (H->path(TG_PATH_KIND_RUN, NULL, run, sizeof run) >= 0) {
        /* `run` is this module's run dir (run/menu/); the contract's name is relative to run/
         * and starts with "menu/" */
        snprintf(g_launch, sizeof g_launch, "%s/%s", run, strchr(TG_FILE_LAUNCH, '/') + 1);
        take_requests(1);
        pthread_t t;
        pthread_attr_t a;
        pthread_attr_init(&a);
        pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&t, &a, launch_worker, NULL) != 0) TG_LOG(H, TG_ERROR, "no launch thread");
        pthread_attr_destroy(&a);
    }
    return 0;
}
