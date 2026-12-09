/*
 * pip_swap — on a double tap, keep the quad's video full screen and show the
 * goggles' camera small in the top left (stock: camera full screen, quad small).
 *
 * The double-tap view ("virtual liveview") is built by DJI's media server, not by
 * the UI, so this library works in two processes:
 *   - in dji_glasses (preloaded by tinkerglass): tg_mod_init restarts
 *     dji_media_server with this library preloaded, once per boot, before the UI
 *     connects to it (the UI does not reconnect to a restarted media server);
 *   - in dji_media_server: interposes three calls of the virtual liveview
 *     (libWorkModeLiveview.so / libOmxDspProjector.so, fw 01.00.1600):
 *       VirtualBackVST::setScalerOutput   camera GDC output 1920x1080 -> 640x360
 *                                         (the video plane cannot scale)
 *       DspProjector::projectorParamInit  the quad's virtual screen: centred and
 *                                         the size of the display
 *       duss_hal_display_plane_blending_set  camera plane on top at the top left
 *     and reads the "enabled" setting at every double tap (off = stock view).
 * Measurements behind the numbers: the PIP swap notes of the session that wrote this.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#define _GNU_SOURCE
#include <android/log.h>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/system_properties.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "tg.h"

TG_MOD("pip_swap");

#define EXPORT __attribute__((visibility("default")))
#define MS_BIN "/system/bin/dji_media_server"
#define MS_COMM "dji_media_serve"   /* comm is cut to 15 characters */
#define CONF TG_PATH_CONFIG "/pip_swap.conf"

/* camera window: GDC output size, position, plane order (the kernel accepts 0..2; the quad's
 * plane is 2 in this view, the GUI 1) */
enum { CAM_W = 640, CAM_H = 360, CAM_X = 64, CAM_Y = 48, CAM_ORDER = 2, QUAD_ORDER = 0 };
/* quad's virtual screen, in the projector's plane units at scale 0.25 (z = -2058): measured
 * 2.98 px per unit across, 3.02 down, centre at (350,182) px for an unshifted plane */
#define PROJ_SCALE 0.25f
enum { PROJ_DX = 211, PROJ_DY = 120, PROJ_HW = 322, PROJ_HH = 179 };
#define PROJ_PLANE_OFS 0x348        /* initPlane v0..v3 (x,y,z floats) in DspProjector, fw 1600 */

static void ms_log(const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    __android_log_vprint(ANDROID_LOG_INFO, "pip_swap", fmt, a);
    va_end(a);
}

/* ---------- in dji_media_server ---------- */

typedef struct __attribute__((packed)) {
    unsigned char enable, glb_alpha_en, pre_blend, pad0;
    unsigned int glb_alpha_val;
    unsigned char alg, order, pad1[2];
    unsigned int pos;
    int hoffset, voffset;
    unsigned char rest[32];         /* room for fields we don't know; copied as is */
} blend_t;
typedef int (*bset_fn)(void *, signed char, void *);

static bset_fn real_bset;
static void *volatile g_cam_h, *volatile g_quad_h;
static blend_t g_cam_b, g_quad_b;
static volatile int g_active, g_placed;
static void quad_full(void);

static int enabled(void) {
    char buf[256] = "";
    int fd = open(CONF, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        int n = read(fd, buf, sizeof buf - 1);
        close(fd);
        if (n > 0) buf[n] = 0;
    }
    return !strstr(buf, "enabled=0");
}

static void *sym(const char *lib, const char *name) {
    void *h = dlopen(lib, RTLD_NOW | RTLD_NOLOAD);
    void *f = h ? dlsym(h, name) : NULL;
    if (!f) ms_log("cannot find %s in %s", name, lib);
    return f;
}

/* The camera sink sets its blending twice at start (origin, then centred). The window is placed
 * from this thread after the first call; the sink's later calls are rewritten to the same place. */
static void *placer(void *arg) {
    (void)arg;
    for (int i = 0; i < 30 && g_active; i++) {
        usleep(100000);
        if (!g_cam_h) continue;
        if (g_quad_h) {
            blend_t q = g_quad_b;
            q.order = QUAD_ORDER;
            if (real_bset(g_quad_h, 5, &q)) ms_log("quad plane order failed");
        }
        blend_t b = g_cam_b;
        b.hoffset = CAM_X;
        b.voffset = CAM_Y;
        b.order = CAM_ORDER;
        g_placed = 1;
        int r = real_bset(g_cam_h, 4, &b);
        ms_log("camera window at %d,%d order %d: %d", CAM_X, CAM_Y, CAM_ORDER, r);
        usleep(500000);
        if (g_active) quad_full();
        break;
    }
    return NULL;
}

EXPORT int _ZN3dji14VirtualBackVST15setScalerOutputEjj(void *self, unsigned w, unsigned h) {
    static int (*real)(void *, unsigned, unsigned);
    if (!real) real = (int (*)(void *, unsigned, unsigned))sym("libWorkModeLiveview.so",
                                                               "_ZN3dji14VirtualBackVST15setScalerOutputEjj");
    if (!real) return -1;
    g_active = enabled();
    g_placed = 0;
    g_cam_h = g_quad_h = NULL;
    if (!g_active) return real(self, w, h);
    int r = real(self, CAM_W, CAM_H);
    ms_log("camera %ux%u -> %dx%d: %d", w, h, CAM_W, CAM_H, r);
    pthread_t t;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &a, placer, NULL)) ms_log("no placer thread");
    return r;
}

/* Applied from the placer thread once the view runs: set at projectorParamInit time (before the
 * first frame) the quad's video stayed black, moved later it shows (seen on the goggles). */
static void *volatile g_proj;
static void quad_full(void) {
    static void (*scale)(void *, float);
    void *self = g_proj;
    if (!self) return;
    if (!scale) scale = (void (*)(void *, float))sym("libOmxDspProjector.so", "_ZN3dji12DspProjector20setVirtualPlaneScaleEf");
    if (!scale) return;
    float *v = (float *)((char *)self + PROJ_PLANE_OFS);
    /* stock plane: v0 (-80,-45), v1 (-80,45), v2 (80,45), v3 (80,-45) */
    if (v[0] != -80.f || v[1] != -45.f || v[6] != 80.f || v[7] != 45.f) {
        ms_log("projector plane not as expected (%.1f,%.1f): left alone", v[0], v[1]);
        return;
    }
    static const int sx[4] = { -1, -1, 1, 1 }, sy[4] = { -1, 1, 1, -1 };
    for (int i = 0; i < 4; i++) {
        v[i * 3] = PROJ_DX + sx[i] * PROJ_HW;
        v[i * 3 + 1] = PROJ_DY + sy[i] * PROJ_HH;
    }
    scale(self, PROJ_SCALE);        /* writes z and recomputes the current plane */
    ms_log("quad screen full size");
}

EXPORT int _ZN3dji12DspProjector18projectorParamInitEv(void *self) {
    static int (*real)(void *);
    if (!real) real = (int (*)(void *))sym("libOmxDspProjector.so", "_ZN3dji12DspProjector18projectorParamInitEv");
    if (!real) return -1;
    int r = real(self);
    g_proj = self;
    return r;
}

EXPORT int duss_hal_display_plane_blending_set(void *h, signed char plane, void *cfg) {
    if (!real_bset) real_bset = (bset_fn)dlsym(RTLD_NEXT, "duss_hal_display_plane_blending_set");
    if (!real_bset) return -1;
    if (g_active && cfg) {
        if (plane == 4 && !g_cam_h) { memcpy(&g_cam_b, cfg, sizeof g_cam_b); g_cam_h = h; }
        if (plane == 5) { memcpy(&g_quad_b, cfg, sizeof g_quad_b); g_quad_h = h; }
        if (plane == 4 && h == g_cam_h && g_placed) {
            blend_t b;
            memcpy(&b, cfg, sizeof b);
            b.hoffset = CAM_X;
            b.voffset = CAM_Y;
            b.order = CAM_ORDER;
            return real_bset(h, plane, &b);
        }
        if (plane == 5 && h == g_quad_h && g_placed) {
            blend_t q;
            memcpy(&q, cfg, sizeof q);
            q.order = QUAD_ORDER;
            return real_bset(h, plane, &q);
        }
    }
    return real_bset(h, plane, cfg);
}

EXPORT int duss_hal_display_release_plane(void *h, int plane) {
    static int (*real)(void *, int);
    if (!real) real = (int (*)(void *, int))dlsym(RTLD_NEXT, "duss_hal_display_release_plane");
    if (h && h == g_cam_h) { g_active = 0; g_placed = 0; g_cam_h = g_quad_h = NULL; }
    return real ? real(h, plane) : -1;
}

/* ---------- in dji_glasses ---------- */

static const tg_host *H;

/* pids of running media servers; sets *ours when one has this library mapped */
static int media_servers(int *pids, int max, const char *lib, int *ours) {
    int n = 0;
    *ours = 0;
    DIR *d = opendir("/proc");
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        int pid = atoi(e->d_name);
        if (pid <= 0) continue;
        char p[64], comm[32] = "";
        snprintf(p, sizeof p, "/proc/%d/comm", pid);
        int fd = open(p, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        int k = read(fd, comm, sizeof comm - 1);
        close(fd);
        if (k <= 0 || strncmp(comm, MS_COMM, strlen(MS_COMM))) continue;
        if (n < max) pids[n++] = pid;
        snprintf(p, sizeof p, "/proc/%d/maps", pid);
        FILE *f = fopen(p, "re");
        if (!f) continue;
        char line[512];
        while (fgets(line, sizeof line, f))
            if (strstr(line, lib)) { *ours = pid; break; }
        fclose(f);
    }
    closedir(d);
    return n;
}

/* pid of a running process whose comm starts with `comm`, 0 if none */
static int find_comm(const char *comm) {
    DIR *d = opendir("/proc");
    if (!d) return 0;
    struct dirent *e;
    int found = 0;
    while (!found && (e = readdir(d))) {
        int pid = atoi(e->d_name);
        if (pid <= 0) continue;
        char p[64], c[32] = "";
        snprintf(p, sizeof p, "/proc/%d/comm", pid);
        int fd = open(p, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        int k = read(fd, c, sizeof c - 1);
        close(fd);
        if (k > 0 && !strncmp(c, comm, strlen(comm))) found = pid;
    }
    closedir(d);
    return found;
}

static void sleep_ms(int ms);

/* dji_media_player serves the media server; after its server is killed it never answers the
 * next one's create() and the new server and the UI hang (black screen, seen on the goggles).
 * Restart it from init before starting a new server. */
static void restart_player(void) {
    if (__system_property_set("dji.media_player", "0")) { TG_LOG(H, TG_WARN, "cannot stop dji_media_player"); return; }
    for (int t = 0; t < 30 && find_comm("dji_media_play"); t++) sleep_ms(100);
    int left = find_comm("dji_media_play");
    if (left) kill(left, SIGKILL);
    __system_property_set("dji.media_player", "1");
    for (int t = 0; t < 30 && !find_comm("dji_media_play"); t++) sleep_ms(100);
    sleep_ms(300);
}

static int ms_ready(const char *lib) {
    int pids[4], ours;
    media_servers(pids, 4, lib, &ours);
    if (!ours) return 0;
    char p[64], line[512];
    snprintf(p, sizeof p, "/proc/%d/maps", ours);
    FILE *f = fopen(p, "re");
    if (!f) return 0;
    int ok = 0;
    while (!ok && fgets(line, sizeof line, f)) ok = strstr(line, "libWorkModeLiveview.so") != NULL;
    fclose(f);
    return ok;
}

static void start_ms(const char *lib) {
    char pre[600];
    snprintf(pre, sizeof pre, "LD_PRELOAD=%s", lib);
    pid_t c = fork();
    if (c < 0) return;
    if (c == 0) {                   /* child: detach, so init reaps the server and tgd's stop of the UI leaves it */
        setsid();
        if (fork() != 0) _exit(0);
        for (int fd = 3; fd < 1024; fd++) close(fd);
        int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); if (nul > 2) close(nul); }
        if (chdir("/")) {}
        char *argv[] = { (char *)MS_BIN, NULL };
        char *envp[] = { (char *)"PATH=/sbin:/system/sbin:/system/bin:/system/xbin", (char *)"ANDROID_ROOT=/system",
                         (char *)"ANDROID_DATA=/data", pre, NULL };
        execve(MS_BIN, argv, envp);
        _exit(127);
    }
    while (waitpid(c, NULL, 0) < 0) {}
}

static void sleep_ms(int ms) {
    struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&t, NULL);
}

EXPORT int tg_mod_init(const tg_host *host) {
    H = host;
    char on[8] = "1";
    H->cfg_get("pip_swap", "enabled", on, sizeof on);
    Dl_info di;
    if (!dladdr((void *)ms_log, &di)   /* a hidden symbol: tg_mod_init resolves to the first module exporting it */
         || !di.dli_fname) return TG_LOG(H, TG_ERROR, "cannot find own path"), -1;
    const char *lib = di.dli_fname;
    int pids[8], ours;
    int n = media_servers(pids, 8, lib, &ours);   /* full path: a new install replaces an older build */
    if (ours) return TG_LOG(H, TG_INFO, "media server %d already carries the swap", ours), 0;
    if (on[0] != '1') return TG_LOG(H, TG_INFO, "off: media server left stock"), 0;

    /* runs before the UI's main(): the UI must find the new server, not the old one */
    TG_LOG(H, TG_INFO, "restarting the media server (%d running) with the swap", n);
    /* without stopping init's service, init would start a second server after the kill */
    if (__system_property_set("dji.media_server", "0"))
        return TG_LOG(H, TG_ERROR, "cannot stop the media server service: left stock"), -1;
    sleep_ms(500);
    for (int i = 0; i < n; i++) kill(pids[i], SIGTERM);
    for (int t = 0; t < 30 && media_servers(pids, 8, "-", &ours); t++) sleep_ms(100);
    n = media_servers(pids, 8, "-", &ours);
    for (int i = 0; i < n; i++) kill(pids[i], SIGKILL);
    sleep_ms(300);
    restart_player();
    start_ms(lib);
    for (int t = 0; t < 100 && !ms_ready(lib); t++) sleep_ms(100);
    if (!ms_ready(lib)) {
        TG_LOG(H, TG_ERROR, "media server did not start with the swap: back to stock");
        n = media_servers(pids, 8, "-", &ours);
        for (int i = 0; i < n; i++) kill(pids[i], SIGKILL);
        restart_player();
        __system_property_set("dji.media_server", "1");
        return -1;
    }
    sleep_ms(1000);
    TG_LOG(H, TG_INFO, "media server restarted with the swap");
    return 0;
}
