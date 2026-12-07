/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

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
static void mod_values(const modset_t *m, char *out, size_t n);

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

#define REFRESH_MS 1500
#define PENDING_MS 400
#define WANT_MS 8000
#define NOTE_MS 1500

static char g_str[320][192];
static int g_strn;
static int g_home_seed, g_seeded;
static int g_error_total;
static char g_err_text[2][176], g_err_time[2][12];
static int g_err_src[2], g_nerr;

static int tail_scan(void);
static void source_path(int src, char *p, size_t n);
static void change(field_t *f, int dir);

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

typedef struct {
    char value[TXT], detail[TXT], shot[24], shortv[24];
    uint32_t dot;
    int bars, ap, failed;
    int viewers, fps, kbit;
} status_t;

static int proc_rssi(const char *ifname, int *out) {
    char p[TGC_PATH_MAX], text[4096], line[256];
    size_t il = strlen(ifname);
    if (!il || tgc_read(tgc_path(p, sizeof p, "/proc/net/wireless"), text, sizeof text) < 0) return 0;
    for (const char *s = text; s && *s; s = strchr(s, '\n') ? strchr(s, '\n') + 1 : NULL) {
        size_t l = strcspn(s, "\n");
        if (l >= sizeof line) l = sizeof line - 1;
        memcpy(line, s, l);
        line[l] = 0;
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, ifname, il) || p[il] != ':') continue;
        char a[24], b[24], c[24];
        if (sscanf(p + il + 1, "%23s %23s %23s", a, b, c) != 3) return 0;
        int v = atoi(c);
        if (v > 0 && v < 256) v -= 256;
        if (v < -127 || v > 0) return 0;
        *out = v;
        return 1;
    }
    return 0;
}

static int lease_clients(void) {
    char raw[4096], line[256];
    int n = 0;
    if (run_read("network/dnsmasq.leases", raw, sizeof raw) < 0) return 0;
    for (const char *s = raw; s && *s; s = strchr(s, '\n') ? strchr(s, '\n') + 1 : NULL) {
        size_t l = strcspn(s, "\n");
        if (l >= sizeof line) l = sizeof line - 1;
        memcpy(line, s, l);
        line[l] = 0;
        unsigned long long expiry;
        char mac[32] = "", ip[40] = "";
        if (sscanf(line, "%llu %31s %39s", &expiry, mac, ip) == 3 && expiry && *mac) n++;
    }
    return n;
}

static int arp_clients(const char *ifname) {
    char p[TGC_PATH_MAX], text[4096], line[256];
    int n = 0;
    if (!*ifname || tgc_read(tgc_path(p, sizeof p, "/proc/net/arp"), text, sizeof text) < 0) return 0;
    for (const char *s = text; s && *s; s = strchr(s, '\n') ? strchr(s, '\n') + 1 : NULL) {
        size_t l = strcspn(s, "\n");
        if (l >= sizeof line) l = sizeof line - 1;
        memcpy(line, s, l);
        line[l] = 0;
        char ip[48], type[16], flags[16], mac[32], mask[16], dev[32];
        if (sscanf(line, "%47s %15s %15s %31s %15s %31s", ip, type, flags, mac, mask, dev) == 6 &&
            !strcmp(dev, ifname) && (strtoul(flags, NULL, 16) & 2))
            n++;
    }
    return n;
}

static void wifi_status(status_t *s) {
    char p[TGC_PATH_MAX], text[1024] = "", state[16] = "", mode[16] = "", ssid[64] = "", addr[48] = "";
    char pid[24] = "", band[24] = "", ifname[24] = "";
    snprintf(p, sizeof p, "%s/%s", TG_NETWORK_MOD, TG_NETWORK_STATE_FILE);
    if (run_read(p, text, sizeof text)) {
        state_value(text, "state", state, sizeof state);
        state_value(text, "mode", mode, sizeof mode);
        state_value(text, "ssid", ssid, sizeof ssid);
        state_value(text, "address", addr, sizeof addr);
        state_value(text, "pid", pid, sizeof pid);
        state_value(text, "band", band, sizeof band);
        state_value(text, "interface", ifname, sizeof ifname);
    }
    if (!pid_alive(atol(pid))) state[0] = 0;
    int ap = !strcmp(mode, "ap");
    s->detail[0] = s->shot[0] = s->shortv[0] = 0;
    s->bars = s->ap = s->failed = 0;
    s->viewers = -1;
    s->fps = s->kbit = 0;
    s->ap = ap;
    if (!strcmp(state, "up")) {
        int rssi = 0, have = !ap && proc_rssi(ifname, &rssi), clients = 0;
        if (ap) {
            int arp = arp_clients(ifname), lease = lease_clients();
            clients = arp > lease ? arp : lease;
        }
        if (have) s->bars = rssi >= -55 ? 4 : rssi >= -65 ? 3 : rssi >= -75 ? 2 : 1;
        size_t dl = 0;
        dl += (size_t)snprintf(s->detail + dl, sizeof s->detail - dl, "%s", *addr ? addr : "no address yet");
        if (ap) {
            snprintf(s->value, TXT, "%s", ssid);
            snprintf(s->detail + dl, sizeof s->detail - dl, "  ·  %d device%s", clients, clients == 1 ? "" : "s");
            snprintf(s->shortv, sizeof s->shortv, "Hotspot");
            snprintf(s->shot, sizeof s->shot, "AP");
        } else {
            snprintf(s->value, TXT, "Joined %s", ssid);
            if (have) snprintf(s->detail + dl, sizeof s->detail - dl, "  ·  %d dBm", rssi);
            snprintf(s->shortv, sizeof s->shortv, "Joined");
            snprintf(s->shot, sizeof s->shot, "JOIN");
        }
        s->dot = TG_UI_DOT_GREEN;
        return;
    }
    if (!strcmp(state, "starting") || !strcmp(state, "stopping")) {
        int starting = state[2] == 'a';
        snprintf(s->value, TXT, "%s", starting ? (ap ? "Starting hotspot…" : "Connecting…") : "Turning off…");
        snprintf(s->shortv, sizeof s->shortv, "%s", starting ? "Starting" : "Stopping");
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
        snprintf(s->shortv, sizeof s->shortv, "Failed");
        snprintf(s->shot, sizeof s->shot, "FAILED");
        s->dot = TG_UI_DOT_RED;
        s->failed = 1;
        return;
    }
    snprintf(s->value, TXT, "Off");
    snprintf(s->shortv, sizeof s->shortv, "Off");
    if (!strcmp(cfg, "off")) snprintf(s->detail, TXT, "Mode is off");
    else snprintf(s->detail, TXT, "Mode is %s", !strcmp(cfg, "ap") ? "hotspot" : "join");
    s->dot = TG_UI_DOT_GREY;
}

static void cast_status(int on, status_t *s) {
    char text[256], where[96] = "";
    int v = -1, fps = 0, kbit = 0;
    s->detail[0] = s->shot[0] = s->shortv[0] = 0;
    s->bars = s->ap = s->failed = 0;
    s->viewers = -1;
    s->fps = s->kbit = 0;
    if (on && run_read("screencast/viewers", text, sizeof text)) sscanf(text, "%d %d %d", &v, &fps, &kbit);
    if (on && run_read("screencast/net", where, sizeof where)) where[strcspn(where, "\n")] = 0;
    else where[0] = 0;
    if (!on) {
        snprintf(s->value, TXT, "Off");
        snprintf(s->detail, TXT, "Switch it on to share the view");
        snprintf(s->shortv, sizeof s->shortv, "Off");
        s->dot = TG_UI_DOT_GREY;
        return;
    }
    s->viewers = v;
    s->fps = fps;
    s->kbit = kbit;
    if (v < 0) snprintf(s->value, TXT, "On");
    else if (v > 0) snprintf(s->value, TXT, "%d watching", v);
    else snprintf(s->value, TXT, "On, no viewers");
    snprintf(s->shortv, sizeof s->shortv, "%s", v > 0 ? s->value : "On");
    if (fps > 0) snprintf(s->detail, TXT, "%s%d fps  ·  %.1f Mbit/s", v > 0 ? "" : "waiting  ·  ", fps, kbit / 1000.0);
    else if (v == 0) snprintf(s->detail, TXT, "Waiting for a viewer");
    s->dot = v > 0 ? TG_UI_DOT_GREEN : TG_UI_DOT_BLUE;
    snprintf(s->shot, sizeof s->shot, "%s", *where ? "LAN" : "USB");
}

#define MAX_CONN 6
#define HOME_ROWS 2
#define HOME_MODS 4

typedef struct {
    char addr[40], name[48], mac[20];
    int hot, watching, fps;
} conn_t;

static conn_t g_conn[MAX_CONN];
static int g_nconn;

static int hex2(const char *s) {
    int v = 0;
    for (int i = 0; i < 2; i++) {
        int c = s[i];
        v = v * 16 + (c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c - 'A' + 10);
    }
    return v;
}

static int ipv4_of(const char *hex, char *out, size_t n) {
    if (strlen(hex) != 8) return 0;
    int a = hex2(hex + 6), b = hex2(hex + 4), c = hex2(hex + 2), d = hex2(hex);
    snprintf(out, n, "%d.%d.%d.%d", a, b, c, d);
    return 1;
}

static conn_t *conn_find(const char *addr) {
    for (int i = 0; i < g_nconn; i++) if (!strcmp(g_conn[i].addr, addr)) return &g_conn[i];
    return NULL;
}

static void conn_add(const char *addr, const char *name, const char *mac) {
    conn_t *c = conn_find(addr);
    if (!c) {
        if (g_nconn >= MAX_CONN) return;
        c = &g_conn[g_nconn++];
        snprintf(c->addr, sizeof c->addr, "%s", addr);
    }
    if (name && *name) snprintf(c->name, sizeof c->name, "%s", name);
    if (mac && *mac) snprintf(c->mac, sizeof c->mac, "%s", mac);
}

static void hotspot_devices(void) {
    char raw[4096], line[256];
    if (run_read("network/dnsmasq.leases", raw, sizeof raw) < 0) return;
    for (const char *s = raw; s && *s; s = strchr(s, '\n') ? strchr(s, '\n') + 1 : NULL) {
        size_t l = strcspn(s, "\n");
        if (l >= sizeof line) l = sizeof line - 1;
        memcpy(line, s, l);
        line[l] = 0;
        unsigned long long expiry;
        char mac[32] = "", ip[40] = "", name[48] = "";
        if (sscanf(line, "%llu %31s %39s %47s", &expiry, mac, ip, name) < 3 || !expiry || strlen(mac) < 2) continue;
        if (!strcmp(name, "*")) name[0] = 0;
        conn_add(ip, name, mac);
        conn_t *c = conn_find(ip);
        if (c) c->hot = 1;
    }
}

static int cast_port(const char *key, int dflt) {
    char v[16];
    if (tgc_cfg_get("screencast", key, v, sizeof v) < 0) return dflt;
    int p = atoi(v);
    return p > 0 && p < 65536 ? p : dflt;
}

static void cast_viewers(int cast_on, int fps) {
    if (!cast_on) return;
    int ports[3], np = 0;
    ports[np++] = cast_port("port", 47800);
    ports[np++] = cast_port("http_port", 47802);
    ports[np++] = cast_port("https_port", 47803);
    static char raw[8192];
    char path[TGC_PATH_MAX];
    if (tgc_read(tgc_path(path, sizeof path, "/proc/net/tcp"), raw, sizeof raw) < 0) return;
    for (const char *s = raw; s && *s; s = strchr(s, '\n') ? strchr(s, '\n') + 1 : NULL) {
        unsigned sl;
        char local[64] = "", rem[64] = "", st[8] = "";
        if (sscanf(s, " %u: %63s %63s %7s", &sl, local, rem, st) != 4 || strcmp(st, "01")) continue;
        char *lp = strchr(local, ':'), *rp = strchr(rem, ':');
        if (!lp || !rp) continue;
        int port = (int)strtol(lp + 1, NULL, 16), want = 0;
        for (int i = 0; i < np; i++) want |= port == ports[i];
        if (!want) continue;
        *rp = 0;
        char addr[40];
        if (!ipv4_of(rem, addr, sizeof addr) || !strcmp(addr, "0.0.0.0") || !strncmp(addr, "127.", 4)) continue;
        conn_t *c = conn_find(addr);
        if (!c) {
            conn_add(addr, NULL, NULL);
            c = conn_find(addr);
        }
        if (!c) continue;
        c->watching = 1;
        c->fps = fps;
    }
}

static void home_conns(int cast_on, int fps) {
    g_nconn = 0;
    hotspot_devices();
    cast_viewers(cast_on, fps);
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

static const char *const WIFI_MODES[] = { "off", "join", "ap" };

static const char *wifi_mode_name(const char *mode) {
    return !strcmp(mode, "ap") ? "Hotspot" : !strcmp(mode, "join") ? "Join a network" : "Off";
}

static void wifi_mode(char *out, size_t n) {
    if (tgc_cfg_get(TG_NETWORK_MOD, "mode", out, (int)n) < 0 || !*out) snprintf(out, n, "off");
}

static int wifi_mode_index(const char *mode) {
    for (int i = 0; i < 3; i++) if (!strcmp(WIFI_MODES[i], mode)) return i;
    return 0;
}

static int wifi_link_up(void) {
    char p[TGC_PATH_MAX], b[1024], v[24], st[16] = "";
    snprintf(p, sizeof p, "%s/%s", TG_NETWORK_MOD, TG_NETWORK_STATE_FILE);
    if (!run_read(p, b, sizeof b)) return 0;
    state_value(b, "state", st, sizeof st);
    return !strcmp(st, "up") && pid_alive(state_value(b, "pid", v, sizeof v) ? atol(v) : 0);
}

static const char *net_bin(void) {
    static char p[TGC_PATH_MAX];
    for (int i = 0; i < g_napps; i++)
        if (!strcmp(g_apps[i].mod, TG_NETWORK_MOD) && g_apps[i].kind == APP_APP) {
            tgc_join(p, sizeof p, TG_PATH_CURRENT, g_apps[i].run);
            return p;
        }
    return NULL;
}

/* the network mod's own environment: ours says TG_CONFIG_FILE=core.settings.conf and
 * run/settings, which `network up` would read as mode off (mods/network/README.md) */
static char **net_env(void) {
    static char mod[] = "TG_MOD_ID=" TG_NETWORK_MOD;
    static char run[300], cfg[300];
    snprintf(run, sizeof run, "TG_RUN_DIR=%s/" TG_NETWORK_MOD, TG_PATH_RUN);
    snprintf(cfg, sizeof cfg, "TG_CONFIG_FILE=%s/" TG_NETWORK_MOD ".conf", TG_PATH_CONFIG);
    extern char **environ;
    int n = 0;
    while (environ[n]) n++;
    char **env = calloc((size_t)n + 4, sizeof *env);
    if (!env) return NULL;
    int k = 0;
    for (int i = 0; i < n; i++)
        if (strncmp(environ[i], "TG_MOD_ID=", 10) && strncmp(environ[i], "TG_RUN_DIR=", 11) &&
            strncmp(environ[i], "TG_CONFIG_FILE=", 15))
            env[k++] = environ[i];
    env[k++] = mod;
    env[k++] = run;
    env[k++] = cfg;
    return env;
}

static void net_cmd(const char *arg) {
    const char *bin = net_bin();
    if (!bin) return;
    char **env = net_env();
    if (!env) return;
    pid_t pid = fork();
    if (pid < 0) { free(env); return; }
    if (pid == 0) {
        for (int fd = 3; fd < 64; fd++) close(fd);
        int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); }
        execle(bin, "network", arg, (char *)NULL, env);
        _exit(127);
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    free(env);
}

static void wifi_mode_cycle(tg_ui *ui, int dir) {
    char cur[16], next[16];
    wifi_mode(cur, sizeof cur);
    int i = (wifi_mode_index(cur) + dir + 3) % 3;
    snprintf(next, sizeof next, "%s", WIFI_MODES[i]);
    const char *key = "mode";
    if (tgc_cfg_set(TG_NETWORK_MOD, 1, &key, (const char *[]){ next }, NULL, NULL, 0) < 0) {
        tgc_log('E', "settings", "cannot save the Wi-Fi mode: %s", strerror(errno));
        return;
    }
    int up = wifi_link_up();
    if (up) {
        tg_ui_message(ui, strf("Wi-Fi: %s…", wifi_mode_name(next)), "Switching the link");
        tg_ui_present(ui);
        net_cmd("down");
    }
    if (i != 0) {
        if (!up) {
            tg_ui_message(ui, strf("Wi-Fi: %s…", wifi_mode_name(next)), "Bringing the link up");
            tg_ui_present(ui);
        }
        net_cmd("up");
    }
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

static void launch(const app_t *a) {
    char p[TGC_PATH_MAX], line[TXT + 2];
    tgc_join(p, sizeof p, TG_PATH_RUN, TG_FILE_LAUNCH_REQ);
    int len = snprintf(line, sizeof line, "%s\n", a->id);
    if (tgc_write_atomic(p, line, (size_t)len, 0644) < 0)
        tgc_log('E', "settings", "cannot request %s: %s", a->id, strerror(errno));
}

static void toggle_app(app_t *a) {
    a->want = !(a->want >= 0 ? a->want : toggle_on(a));
    a->until = tgc_mono_ms() + WANT_MS;
    launch(a);
}

static int have_mod(const char *id) {
    for (int i = 0; i < g_napps; i++) if (!strcmp(g_apps[i].mod, id)) return 1;
    return 0;
}

static int net_page_app(void) {
    for (int i = 0; i < g_napps; i++) if (!strcmp(g_apps[i].mod, TG_NETWORK_MOD) && g_apps[i].kind == APP_APP) return i;
    return -1;
}

enum { TAB_HOME, TAB_APPS, TAB_MODS, TAB_LOGS, TAB_SYSTEM, NTABS };
enum { R_NONE = -1, R_APP, R_MOD, R_ACT, R_FIELD, R_APPLY, R_SRC, R_LVL, R_MODF, R_WMODE, R_NET, R_ERR };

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

static int serving_pc(void) {
    char b[24] = "";
    if (run_read("pcdisplay/ready", b, sizeof b) < 0) return 0;
    return pid_alive(atol(b));
}

static int mod_icon(const char *id) {
    if (!strcmp(id, "background")) return TG_ICON_PICTURE;
    if (!strcmp(id, "screencast")) return TG_ICON_CAST;
    if (!strcmp(id, "pcdisplay")) return TG_ICON_DISPLAY;
    return TG_ICON_SETTINGS;
}

static const char *wifi_reading(const status_t *wifi) {
    if (*wifi->detail) return strf("%s  ·  %s", wifi->value, wifi->detail);
    return strf("%s", wifi->value);
}

static const char *cast_reading(const status_t *cast, int on) {
    if (!on) return "Off  ·  switch it on to share the view";
    if (cast->viewers > 0 && cast->fps > 0)
        return strf("%s  ·  %d fps  ·  %.1f Mbit/s", cast->value, cast->fps, cast->kbit / 1000.0);
    if (cast->viewers == 0) return strf("%s  ·  waiting for a viewer", cast->value);
    return strf("%s", cast->value);
}

static void build_home(frame_t *f, const status_t *wifi, const status_t *cast, int show_wifi, int show_cast,
                       int cast_on) {
    char done[MAX_APPS + MAX_MODS][TXT];
    int ndone = 0, hidden = 0;

    if (show_wifi)
        add(f, R_NONE, 0, (tg_ui_item){ .label = "Wi-Fi", .value = wifi->value, .detail = wifi->detail,
                                       .kind = TG_ITEM_HERO, .dot = wifi->dot,
                                       .tag = *wifi->shot ? wifi->shot : NULL,
                                       .icon = wifi->failed ? TG_ICON_FAULT : wifi->ap ? TG_ICON_ROUTER : TG_ICON_SIGNAL,
                                       .level = wifi->bars ? wifi->bars : 1 });
    if (show_cast)
        add(f, R_NONE, 0, (tg_ui_item){ .label = "Screen Cast", .value = cast->value, .detail = cast->detail,
                                       .kind = TG_ITEM_HERO, .dot = cast->dot,
                                       .tag = *cast->shot ? cast->shot : NULL,
                                       .icon = TG_ICON_CAST, .level = cast->viewers > 0 });

    add(f, R_NONE, 0, (tg_ui_item){ .label = "MODS", .kind = TG_ITEM_HEADER });
    int np = net_page_app(), mn = mod_of(TG_NETWORK_MOD);
    if (np >= 0 || mn >= 0 || show_wifi) {
        g_home_seed = f->n;
        add(f, np >= 0 ? R_NET : mn >= 0 ? R_WMODE : R_NONE, np >= 0 ? np : mn,
            (tg_ui_item){ .label = "Wi-Fi", .value = wifi_reading(wifi), .kind = TG_ITEM_LIVE, .dot = wifi->dot,
                          .icon = wifi->failed ? TG_ICON_FAULT : wifi->ap ? TG_ICON_ROUTER : TG_ICON_SIGNAL,
                          .level = wifi->bars, .sw = -1, .keys = "OK  open   ·   ‹ ›  mode" });
        copy(done[ndone++], TG_NETWORK_MOD);
    }
    int sa = app_of("screencast", APP_TOGGLE), sc = mod_of("screencast");
    if (have_mod("screencast") || sc >= 0) {
        int on = sa >= 0 ? (g_apps[sa].want >= 0 ? g_apps[sa].want : toggle_on(&g_apps[sa])) : cast_on;
        add(f, sa >= 0 ? R_APP : sc >= 0 ? R_MOD : R_NONE, sa >= 0 ? sa : sc,
            (tg_ui_item){ .label = "Screen Cast", .value = cast_reading(cast, on), .kind = TG_ITEM_LIVE,
                          .dot = cast->dot, .icon = TG_ICON_CAST, .sw = sa >= 0 ? on : -1,
                          .level = cast->viewers > 0 });
        copy(done[ndone++], "screencast");
    }
    int pa = app_of("pcdisplay", -1);
    if (pa >= 0) {
        int on = serving_pc();
        add(f, R_APP, pa, (tg_ui_item){ .label = "PC Display", .kind = TG_ITEM_LIVE, .sw = -1,
                                       .value = on ? "Serving a PC over USB" : "Idle  ·  connect over USB",
                                       .dot = on ? TG_UI_DOT_GREEN : TG_UI_DOT_GREY, .icon = TG_ICON_DISPLAY });
        copy(done[ndone++], "pcdisplay");
    }
    for (int i = 0; i < g_napps; i++) {
        app_t *a = &g_apps[i];
        int seen = 0;
        for (int j = 0; j < ndone; j++) seen |= !strcmp(done[j], a->mod);
        if (seen) continue;
        int toggle = a->kind == APP_TOGGLE;
        int on = toggle ? (a->want >= 0 ? a->want : toggle_on(a)) : 0;
        if (ndone < HOME_MODS)
            add(f, R_APP, i, (tg_ui_item){ .label = a->label, .kind = TG_ITEM_LIVE, .sw = toggle ? on : -1,
                                          .value = toggle ? (a->want >= 0 ? (a->want ? "Starting…" : "Stopping…")
                                                                         : on ? "On" : "Off")
                                                          : *a->subtitle ? a->subtitle : "Open",
                                          .dot = a->want >= 0 ? TG_UI_DOT_AMBER : 0,
                                          .icon = mod_icon(a->mod) });
        else hidden++;
        copy(done[ndone++], a->mod);
    }
    for (int i = 0; i < g_nmods; i++) {
        int seen = 0;
        for (int j = 0; j < ndone; j++) seen |= !strcmp(done[j], g_mods[i].id);
        if (seen) continue;
        char preview[160];
        mod_values(&g_mods[i], preview, sizeof preview);
        if (ndone < HOME_MODS)
            add(f, R_MOD, i, (tg_ui_item){ .label = g_mods[i].name, .kind = TG_ITEM_LIVE, .sw = -1,
                                          .value = *preview ? strf("%s", preview) : "Settings",
                                          .icon = mod_icon(g_mods[i].id) });
        else hidden++;
        copy(done[ndone++], g_mods[i].id);
    }
    if (hidden)
        add(f, R_NONE, 0, (tg_ui_item){ .label = strf("%d more mod%s in Settings", hidden, hidden == 1 ? "" : "s"),
                                       .kind = TG_ITEM_NOTE });
    if (!ndone)
        add(f, R_NONE, 0, (tg_ui_item){ .label = "No mods yet", .detail = "Install mods to see them here",
                                       .kind = TG_ITEM_TEXT });

    home_conns(cast_on, cast->fps);
    int hot = 0, watching = 0;
    for (int i = 0; i < g_nconn; i++) {
        hot += g_conn[i].hot;
        watching += g_conn[i].watching;
    }
    add(f, R_NONE, 0, (tg_ui_item){ .label = strf("DEVICES & VIEWERS  ·  %d device%s  ·  %d watching%s", hot,
                                                  hot == 1 ? "" : "s", watching,
                                                  g_nconn > HOME_ROWS ? strf("  ·  +%d more", g_nconn - HOME_ROWS) : ""),
                                   .kind = TG_ITEM_HEADER });
    if (!g_nconn)
        add(f, R_NONE, 0, (tg_ui_item){ .label = "Nothing connected yet", .kind = TG_ITEM_NOTE });
    for (int i = 0; i < g_nconn && i < HOME_ROWS; i++) {
        conn_t *c = &g_conn[i];
        const char *name = *c->name ? c->name : *c->mac ? c->mac : c->watching ? "a PC or phone" : "a device";
        add(f, R_NONE, 0, (tg_ui_item){ .label = c->addr, .value = name, .kind = TG_ITEM_ROW, .h = 36,
                                       .icon = c->watching ? TG_ICON_CAST : TG_ICON_PERSON,
                                       .dot = c->watching ? TG_UI_DOT_GREEN : TG_UI_DOT_BLUE,
                                       .tag = c->watching ? (c->fps > 0 ? strf("%d fps", c->fps) : "watching")
                                                          : c->hot ? "hotspot" : NULL });
    }
    add(f, R_NONE, 0, (tg_ui_item){ .label = "RECENT ERRORS", .kind = TG_ITEM_HEADER });
    if (!g_nerr)
        add(f, R_NONE, 0, (tg_ui_item){ .label = "No errors in the log", .kind = TG_ITEM_NOTE });
    for (int i = 0; i < g_nerr; i++)
        add(f, R_ERR, i, (tg_ui_item){ .label = g_err_text[i], .value = *g_err_time[i] ? g_err_time[i] : NULL,
                                      .kind = TG_ITEM_ALERT, .pos = 2 });
}

static void mod_preview(const modset_t *m, char *out, size_t n) {
    out[0] = 0;
    for (int i = 0; i < m->nf && i < 2; i++) {
        const field_t *f = &m->f[i];
        char v[TXT];
        if (!strcmp(f->type, "bool")) snprintf(v, sizeof v, "%s", f->value[0] == '1' ? "on" : "off");
        else if (!strcmp(f->type, "int"))
            snprintf(v, sizeof v, "%s%s%s", f->value, *f->unit && strcmp(f->unit, "%") ? " " : "", f->unit);
        else snprintf(v, sizeof v, "%s", f->value);
        size_t l = strlen(out);
        snprintf(out + l, n - l, "%s%s %s", *out ? "  ·  " : "", f->label, v);
    }
}

static void mod_values(const modset_t *m, char *out, size_t n) {
    out[0] = 0;
    for (int i = 0; i < m->nf && i < 2; i++) {
        const field_t *f = &m->f[i];
        char v[TXT];
        if (!strcmp(f->type, "bool")) snprintf(v, sizeof v, "%s", f->value[0] == '1' ? "on" : "off");
        else if (!strcmp(f->type, "int"))
            snprintf(v, sizeof v, "%s%s%s", f->value, *f->unit && strcmp(f->unit, "%") ? " " : "", f->unit);
        else snprintf(v, sizeof v, "%s", f->value);
        size_t l = strlen(out);
        snprintf(out + l, n - l, "%s%s", *out ? "  ·  " : "", v);
    }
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
        mod_preview(m, preview, sizeof preview);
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

static const char *const SOURCE_NAMES[] = { "Tinkerglass", "Network", "Bridge" };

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

static int log_guess_level(const char *s) {
    if (strstr(s, "error") || strstr(s, "fail") || strstr(s, "refus") || strstr(s, "cannot")) return 2;
    if (strstr(s, "warn") || strstr(s, "weak") || strstr(s, "stale") || strstr(s, "retry")) return 1;
    return 0;
}

static void logs_load(void) {
    static char raw[32768];
    char p[TGC_PATH_MAX];
    source_path(g_src, p, sizeof p);
    g_nlog = 0;
    long len = read_tail(p, raw, sizeof raw);
    if (len <= 0) return;
    char *line[512];
    int nl = 0;
    char *save = NULL;
    for (char *l = strtok_r(raw, "\n", &save); l && nl < 512; l = strtok_r(NULL, "\n", &save)) line[nl++] = l;
    g_ncomp = 0;
    for (int i = 0; i < nl && g_src == 0; i++) {
        char comp[32] = "";
        const char *l = line[i];
        if (!log_line_app(l)) continue;
        const char *st = l + 24;
        while (*st == ' ') st++;
        st++;
        while (*st == ' ') st++;
        const char *br = strchr(st, '[');
        if (!br) continue;
        size_t cl = (size_t)(br - st);
        if (cl >= sizeof comp) cl = sizeof comp - 1;
        memcpy(comp, st, cl);
        comp[cl] = 0;
        int seen = 0;
        for (int j = 0; j < g_ncomp; j++) seen |= !strcmp(g_log_comp[j], comp);
        if (!seen && *comp && g_ncomp < 24) snprintf(g_log_comp[g_ncomp++], 32, "%s", comp);
    }
    for (int i = nl - 1; i >= 0 && g_nlog < LOG_LINES; i--) {
        const char *l = line[i];
        if (!*l) continue;
        char time[12] = "", comp[32] = "";
        int lv = 0;
        const char *msg = l;
        if (log_line_app(l)) {
            memcpy(time, l + 11, 8);
            time[8] = 0;
            const char *t = l + 24;
            while (*t == ' ') t++;
            lv = *t == 'E' ? 2 : *t == 'W' ? 1 : 0;
            t++;
            while (*t == ' ') t++;
            const char *br = strchr(t, '[');
            if (br) {
                size_t cl = (size_t)(br - t);
                if (cl >= sizeof comp) cl = sizeof comp - 1;
                memcpy(comp, t, cl);
                comp[cl] = 0;
                const char *e = strchr(br, ']');
                if (e) msg = e + 1;
                while (*msg == ' ') msg++;
            }
        } else {
            lv = log_guess_level(l);
            if (g_src == 2) {
                const char *sp = strchr(l, ' ');
                if (sp) msg = sp + 1;
            }
        }
        if (g_lvl == 1 && lv < 1) continue;
        if (g_lvl == 2 && lv < 2) continue;
        if (g_src == 0 && g_modf > 0 && strcmp(comp, g_log_comp[g_modf - 1])) continue;
        snprintf(g_log_text[g_nlog], sizeof g_log_text[0], "%s", msg);
        snprintf(g_log_time[g_nlog], sizeof g_log_time[0], "%s", time);
        g_log_lvl[g_nlog] = lv;
        g_nlog++;
    }
    if (g_src != 0) g_modf = 0;
}

static const char *const LEVEL_NAMES[] = { "All levels", "Warnings + errors", "Errors" };

static void source_path(int src, char *p, size_t n) {
    if (src == 0) tgc_join(p, n, TG_PATH_LOG, TG_FILE_LOG);
    else if (src == 1) tgc_join(p, n, TG_PATH_RUN, TG_NETWORK_LOG_FILE);
    else tgc_join(p, n, TG_PATH_RUN, TG_FILE_BRIDGE_LOG);
}

/* the dot on the Logs category and the two newest lines on Home: any error in the recent tail
 * of every source, not only the source the Logs screen happens to show */
static int tail_scan(void) {
    static char raw[32768];
    struct err { int src; char time[12], comp[32], msg[152]; } e[8];
    int ne = 0;
    g_error_total = 0;
    g_nerr = 0;
    for (int src = 0; src < 3; src++) {
        char p[TGC_PATH_MAX];
        source_path(src, p, sizeof p);
        long len = read_tail(p, raw, sizeof raw);
        if (len <= 0) continue;
        char *line[512];
        int nl = 0;
        char *save = NULL;
        for (char *l = strtok_r(raw, "\n", &save); l && nl < 512; l = strtok_r(NULL, "\n", &save)) line[nl++] = l;
        for (int i = nl - 1; i >= 0; i--) {
            const char *l = line[i];
            if (!*l) continue;
            int lv;
            char comp[32] = "", time[12] = "";
            const char *msg = l;
            if (log_line_app(l)) {
                memcpy(time, l + 11, 8);
                time[8] = 0;
                const char *t = l + 24;
                while (*t == ' ') t++;
                lv = *t == 'E' ? 2 : *t == 'W' ? 1 : 0;
                t++;
                while (*t == ' ') t++;
                const char *br = strchr(t, '[');
                if (br) {
                    size_t cl = (size_t)(br - t);
                    if (cl >= sizeof comp) cl = sizeof comp - 1;
                    memcpy(comp, t, cl);
                    comp[cl] = 0;
                    const char *e2 = strchr(br, ']');
                    if (e2) msg = e2 + 1;
                    while (*msg == ' ') msg++;
                }
            } else {
                lv = log_guess_level(l);
            }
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
    for (int i = 0; i < ne && g_nerr < 2; i++) {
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
    for (int i = 0; i < 3; i++)
        add(f, R_SRC, i, (tg_ui_item){ .label = SOURCE_NAMES[i], .kind = TG_ITEM_SEGMENT,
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
    if (what == R_SRC) g_src = (g_src + dir + 3) % 3;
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

int main(void) {
    tgc_log('I', "settings", "start");
    if (load_schema() < 0) tgc_log('W', "settings", "no settings file in the installed version");
    for (int i = 0; i < g_nmods; i++) load_values(&g_mods[i]);
    load_apps();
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
        status_t wifi, cast;
        int show_wifi = have_mod(TG_NETWORK_MOD) || mod_of(TG_NETWORK_MOD) >= 0;
        int show_cast = have_mod("screencast") || mod_of("screencast") >= 0, cast_on = 0;
        pending = 0;
        for (int i = 0; i < g_napps; i++) {
            app_t *a = &g_apps[i];
            if (a->kind != APP_TOGGLE) continue;
            int on = toggle_on(a);
            if (a->want >= 0 && (on == a->want || tgc_mono_ms() > a->until)) a->want = -1;
            if (a->want >= 0) pending = 1;
            if (!strcmp(a->mod, "screencast")) cast_on = a->want >= 0 ? a->want : on;
        }
        wifi_status(&wifi);
        cast_status(cast_on, &cast);
        tail_scan();

        frame_t f = { 0 };
        tg_ui_tab tabs[NTABS];
        build_tabs(tabs);
        tg_ui_line live[2];
        int nlive = 0;
        if (show_wifi) live[nlive++] = (tg_ui_line){ .label = "Wi-Fi", .value = wifi.shortv, .dot = wifi.dot };
        if (show_cast) live[nlive++] = (tg_ui_line){ .label = "Cast", .value = cast.shortv, .dot = cast.dot };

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
                build_home(&f, &wifi, &cast, show_wifi, show_cast, cast_on);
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
            } else if (k == TG_UI_RIGHT || k == TG_UI_OK) {
                focus = 1;
            } else if (k == TG_UI_LEFT) {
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
        if (k == TG_UI_LEFT || k == TG_UI_RIGHT) {
            int dir = k == TG_UI_LEFT ? -1 : 1;
            if (what == R_APP && g_apps[idx].kind == APP_TOGGLE) toggle_app(&g_apps[idx]);
            else if (what == R_WMODE || what == R_NET) wifi_mode_cycle(ui, dir);
            else if (what == R_SRC) { g_src = (g_src + dir + 3) % 3; logs_load(); }
            else if (what == R_LVL) log_filter_step(what, dir);
            else if (what == R_MODF) log_filter_step(what, dir);
            else if (k == TG_UI_LEFT) focus = 0;
            continue;
        }
        if (k != TG_UI_OK) continue;
        if (what == R_APP) {
            app_t *a = &g_apps[idx];
            if (a->kind == APP_APP) { open_app = idx; break; }
            if (a->kind == APP_TOGGLE) toggle_app(a);
            else launch(a);
        } else if (what == R_NET) {
            open_app = idx;
            break;
        } else if (what == R_WMODE) {
            page = idx;
            psel = 0;
            dirty = 0;
            load_values(&g_mods[page]);
        } else if (what == R_ERR) {
            tab = TAB_LOGS;
            focus = 1;
            g_src = g_err_src[idx];
            g_lvl = 2;
            g_modf = 0;
            logs_load();
            sel[TAB_LOGS] = g_logs_first;
        } else if (what == R_MOD) {
            page = idx;
            psel = 0;
            dirty = 0;
            load_values(&g_mods[page]);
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
    if (open_app >= 0) launch(&g_apps[open_app]);
    return 0;
}
