/*
 * Sessions: decide, stop the stock UI, run dji_glasses with the mods,
 * supervise it, and fall back to the stock UI on any failure.
 *
 * Boot sessions (tgd boot) additionally require: armed, no kill switch,
 * firmware build unchanged since install, bypass key not held, and fewer than
 * TG_LIMIT_BOOT_ATTEMPTS_MAX starts that never became healthy. Every check
 * runs before any mod code; every "no" leaves the stock UI alone and SELinux
 * enforcing. Then the switch to permissive (selinux.c), or no session at all.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "tgd.h"
#include "boot.h"

/* Host test builds may shorten the timers; device builds use the contract. */
#ifdef TG_HOST
static long tmo(const char *env, long dflt) {
    const char *v = getenv(env);
    return v ? atol(v) : dflt;
}
#define HEALTH_CHECK_MS tmo("TG_TEST_HEALTH_MS", TG_LIMIT_HEALTH_CHECK_S * 1000L)
#define BOOT_STABLE_MS tmo("TG_TEST_BOOT_STABLE_MS", TG_LIMIT_BOOT_STABLE_S * 1000L)
#define UI_SETTLE_MS tmo("TG_TEST_SETTLE_MS", TG_LIMIT_UI_SETTLE_S * 1000L)
#define BYPASS_POLL_MS tmo("TG_TEST_BYPASS_MS", TG_LIMIT_BYPASS_POLL_MS)
#define RESPAWN_MS tmo("TG_TEST_RESPAWN_MS", 2000)
#else
#define HEALTH_CHECK_MS (TG_LIMIT_HEALTH_CHECK_S * 1000L)
#define BOOT_STABLE_MS (TG_LIMIT_BOOT_STABLE_S * 1000L)
#define UI_SETTLE_MS (TG_LIMIT_UI_SETTLE_S * 1000L)
#define BYPASS_POLL_MS TG_LIMIT_BYPASS_POLL_MS
#define RESPAWN_MS 2000
#endif

static volatile sig_atomic_t g_term;
static void on_term(int sig) { (void)sig; g_term = 1; }

static void runf(char *out, size_t n, const char *name) { tgc_join(out, n, TG_PATH_RUN, name); }
static void statef(char *out, size_t n, const char *name) { tgc_join(out, n, TG_PATH_STATE, name); }

static void set_last_boot(const char *what) {
    char p[TGC_PATH_MAX], ts[32], line[300];
    statef(p, sizeof p, TG_FILE_LAST_BOOT);
    tgc_iso_time(ts, sizeof ts, tgc_now_ms());
    snprintf(line, sizeof line, "%s %s\n", ts, what);
    tgc_write_str(p, line);
}

/* A failed boot start: after the attempt ladder is used up the trigger goes,
 * so the unit boots the stock UI until someone arms boot start again. */
static void boot_failed(const char *what) {
    char p[TGC_PATH_MAX];
    statef(p, sizeof p, TG_FILE_ATTEMPTS);
    long attempts = tgc_read_long(p, TG_LIMIT_BOOT_ATTEMPTS_MAX);
    if (attempts >= TG_LIMIT_BOOT_ATTEMPTS_MAX) {
        boot_trigger_remove();
        set_last_boot("failed: boot start paused until `tg arm`");
    } else {
        char line[120];
        snprintf(line, sizeof line, "%s, retrying on the next boot", what);
        set_last_boot(line);
    }
}

static int acquire_lock(void) {
    char p[TGC_PATH_MAX];
    runf(p, sizeof p, "session.lock");
    int fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    if (flock(fd, LOCK_EX | LOCK_NB) < 0) { close(fd); return -1; }
    return fd;   /* held for the life of the session */
}

static void clear_run(void) {
    static const char *files[] = { TG_FILE_HEALTH, TG_FILE_BREADCRUMB, TG_FILE_CRASH, TG_FILE_SESSION,
                                   TG_FILE_RESTART_REQ, TG_FILE_RELOAD_REQ, TG_FILE_POWER_REQ, TG_FILE_GUI_HIDE,
                                   TG_FILE_GUI_HIDDEN, TG_FILE_UI_BUSY, TG_FILE_SCREENCAP_REQ, TG_FILE_SCREENCAP };
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        char p[TGC_PATH_MAX];
        runf(p, sizeof p, files[i]);
        unlink(p);
    }
}

static void clear_child_files(void) {
    static const char *files[] = { TG_FILE_HEALTH, TG_FILE_BREADCRUMB, TG_FILE_CRASH };
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        char p[TGC_PATH_MAX];
        runf(p, sizeof p, files[i]);
        unlink(p);
    }
}

/* "mods/<id>/..." → id, "core/<n>.so" → core.<n>, loader → loader */
static void mod_of_path(const char *path, char *out, size_t n) {
    const char *s = strstr(path, "/mods/");
    if (s) {
        s += 6;
        const char *e = strchr(s, '/');
        snprintf(out, n, "%.*s", e ? (int)(e - s) : (int)strlen(s), s);
        return;
    }
    s = strstr(path, "/core/");
    if (s) {
        s += 6;
        const char *e = strstr(s, ".so");
        snprintf(out, n, "core.%.*s", e ? (int)(e - s) : (int)strlen(s), s);
        return;
    }
    if (strstr(path, TG_FILE_LOADER)) { snprintf(out, n, "loader"); return; }
    snprintf(out, n, "unknown");
}

/* Most likely culprit of a death: the module whose init was running, else the
 * library the crash address was in. */
static void find_suspect(char *suspect, size_t n, char *detail, size_t dn) {
    char p[TGC_PATH_MAX], buf[512];
    snprintf(suspect, n, "unknown");
    detail[0] = 0;
    runf(p, sizeof p, TG_FILE_BREADCRUMB);
    if (tgc_read(p, buf, sizeof buf) > 0 && !strncmp(buf, "init ", 5)) {
        buf[strcspn(buf, "\n")] = 0;
        mod_of_path(buf + 5, suspect, n);
        snprintf(detail, dn, "died during init of %s", buf + 5);
        return;
    }
    runf(p, sizeof p, TG_FILE_CRASH);
    if (tgc_read(p, buf, sizeof buf) > 0) {
        buf[strcspn(buf, "\n")] = 0;
        char *lib = strstr(buf, "lib=");
        if (lib) {
            char path[400];
            snprintf(path, sizeof path, "%s", lib + 4);
            path[strcspn(path, " ")] = 0;
            mod_of_path(path, suspect, n);
        }
        snprintf(detail, dn, "%s", buf);
    }
}

static void describe(int status, char *out, size_t n) {
    if (WIFSIGNALED(status)) snprintf(out, n, "killed by signal %d", WTERMSIG(status));
    else if (WIFEXITED(status)) snprintf(out, n, "exited with %d", WEXITSTATUS(status));
    else snprintf(out, n, "status 0x%x", status);
}

static void record_crash(const char *why) {
    char suspect[64], detail[400], p[TGC_PATH_MAX], ts[32], line[700];
    find_suspect(suspect, sizeof suspect, detail, sizeof detail);
    tgc_iso_time(ts, sizeof ts, tgc_now_ms());
    snprintf(line, sizeof line, "%s %s; suspect=%s%s%s\n", ts, why, suspect, detail[0] ? "; " : "", detail);
    statef(p, sizeof p, TG_FILE_LAST_CRASH);
    tgc_write_str(p, line);
    tgc_log('E', "tgd", "dji_glasses %s; suspect=%s%s%s", why, suspect, detail[0] ? "; " : "", detail);
}

/* Age of a process in ms (/proc/<pid>/stat starttime against /proc/uptime);
 * -1 if unknown. */
static long proc_age_ms(pid_t pid) {
    char p[64], st[1024], up[64];
    snprintf(p, sizeof p, "/proc/%d/stat", (int)pid);
    if (tgc_read(p, st, sizeof st) <= 0 || tgc_read("/proc/uptime", up, sizeof up) <= 0) return -1;
    char *f = strrchr(st, ')');              /* comm may contain spaces */
    if (!f) return -1;
    /* after ")": field 3 (state) ... field 22 (starttime) = token 19 */
    char *save = NULL, *tok = strtok_r(f + 1, " ", &save);
    for (int i = 0; tok && i < 19; i++) tok = strtok_r(NULL, " ", &save);
    long hz = sysconf(_SC_CLK_TCK);
    if (!tok || hz <= 0) return -1;
    double start_s = (double)strtoull(tok, NULL, 10) / (double)hz;
    double age = atof(up) - start_s;
    return age < 0 ? 0 : (long)(age * 1000);
}

/* Never stop a dji_glasses in the first seconds of its start. The unit once
 * panicked (hung TEE calls) ~2 min after a stock UI was SIGKILLed 1.5 s into
 * its start (docs/safety.md, Known gaps); a UI that has settled has been stopped many times
 * without trouble. At boot the stock UI is older than this already. */
static void let_ui_settle(long age, const char *who) {
    if (age < 0 || age >= UI_SETTLE_MS) return;
    tgc_log('I', "tgd", "%s started %ld ms ago; waiting %ld ms before stopping it", who, age,
            (long)UI_SETTLE_MS - age);
    tgc_sleep_ms((int)(UI_SETTLE_MS - age));
}

long tgd_ui_settle_ms(void) { return UI_SETTLE_MS; }

/* A host asked this session to stop (tgd stop), or init is ending it. */
static int stop_requested(void) {
    char p[TGC_PATH_MAX];
    runf(p, sizeof p, TG_FILE_STOP_REQ);
    return g_term || tgc_exists(p);
}

static void kill_child(pid_t child) {
    if (child <= 0) return;
    kill(child, SIGTERM);
    for (int t = 0; t < 3000; t += 100) {
        if (waitpid(child, NULL, WNOHANG) == child) return;
        tgc_sleep_ms(100);
    }
    kill(child, SIGKILL);
    waitpid(child, NULL, 0);
}

/* Apps the menu started (PC Display's bridge, the settings app) run detached
 * from the UI, in a session of their own, so stopping the UI leaves them
 * running. Stop them first, while the UI they return to still exists: a
 * bridge that outlived its session kept the display planes and the buttons, and the next UI (modded or stock) stayed dark. Everything
 * running from the install area counts, except tgd and the core processes (stopped on
 * its own). Bounded: SIGTERM, up to 3 s, then SIGKILL. */
#define MAX_APPS 32
/* Exited, waiting for its parent (init) to reap it. */
static int is_zombie(pid_t pid) {
    char p[64], st[256];
    snprintf(p, sizeof p, "/proc/%d/stat", (int)pid);
    if (tgc_read(p, st, sizeof st) <= 0) return 1;
    const char *c = strrchr(st, ')');
    return c && c[1] == ' ' && (c[2] == 'Z' || c[2] == 'X');
}
static void stop_apps(void) {
    char root[TGC_PATH_MAX];
    tgc_path(root, sizeof root, TG_PATH_VENDOR_ROOT);
    size_t rl = strlen(root);
    pid_t pids[MAX_APPS];
    int n = 0;
    DIR *d = opendir("/proc");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) && n < MAX_APPS) {
        if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
        pid_t pid = (pid_t)atoi(e->d_name);
        if (pid == getpid()) continue;
        char p[64], exe[TGC_PATH_MAX];
        snprintf(p, sizeof p, "/proc/%d/exe", (int)pid);
        ssize_t k = readlink(p, exe, sizeof exe - 1);
        if (k <= 0) continue;
        exe[k] = 0;
        if (strncmp(exe, root, rl) || exe[rl] != '/') continue;
        const char *base = strrchr(exe, '/') + 1;
        /* tg-usbd belongs to init and outlives sessions: restarting it unbinds USB (usb.c) */
        if (!strncmp(base, "tgd", 3) || cores_is_core(base) || !strcmp(base, strrchr("/" TG_FILE_USBD, '/') + 1)) continue;
        tgc_log('I', "tgd", "stopping %s (pid %d), started from the menu", base, (int)pid);
        kill(pid, SIGTERM);
        pids[n++] = pid;
    }
    closedir(d);
    for (int t = 0; n > 0; t += 100) {
        int alive = 0;
        for (int i = 0; i < n; i++) {
            if (pids[i] <= 0) continue;
            if (kill(pids[i], 0) == 0 && !is_zombie(pids[i])) alive++;
            else pids[i] = 0;
        }
        if (!alive) break;
        if (t >= 3000) {
            for (int i = 0; i < n; i++)
                if (pids[i] > 0) {
                    tgc_log('W', "tgd", "pid %d ignored SIGTERM; killing it", (int)pids[i]);
                    kill(pids[i], SIGKILL);
                }
            break;
        }
        tgc_sleep_ms(100);
    }
}

static void restore_stock(const char *why) {
    tgc_log('W', "tgd", "starting the stock UI (%s)", why);
    plat_service(TG_INIT_UI_SERVICE, 1);
}

#ifndef TG_HOST
/* Kill any dji_glasses still running after init stopped its service. */
static void kill_leftover_ui(void) {
    DIR *d = opendir("/proc");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
        char p[64], cmd[256];
        snprintf(p, sizeof p, "/proc/%s/cmdline", e->d_name);
        if (tgc_read(p, cmd, sizeof cmd) <= 0) continue;
        if (!strcmp(cmd, TG_PATH_UI_BINARY) || !strcmp(cmd, "dji_glasses")) {
            pid_t pid = (pid_t)atoi(e->d_name);
            tgc_log('W', "tgd", "leftover dji_glasses pid %d, terminating", (int)pid);
            kill(pid, SIGTERM);
        }
    }
    closedir(d);
}
#endif

/* Age of the running stock UI in ms, -1 if none or unknown. */
static long stock_ui_age_ms(void) {
#ifdef TG_HOST
    const char *v = getenv("TG_TEST_STOCK_AGE_MS");
    return v ? atol(v) : -1;
#else
    long age = -1;
    DIR *d = opendir("/proc");
    if (!d) return -1;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
        char p[64], cmd[256];
        snprintf(p, sizeof p, "/proc/%s/cmdline", e->d_name);
        if (tgc_read(p, cmd, sizeof cmd) <= 0) continue;
        if (!strcmp(cmd, TG_PATH_UI_BINARY)) {
            long a = proc_age_ms((pid_t)atoi(e->d_name));
            if (a >= 0 && (age < 0 || a < age)) age = a;
        }
    }
    closedir(d);
    return age;
#endif
}

/* Stop the stock UI for the modded one. 1 (stock UI untouched) when a stop is requested while
 * it settles: a host that starts and then stops right away (the app's Stop while the mods are
 * starting) must not get the stock UI stopped, a modded UI started and, after that one has
 * settled too, the stock UI back (half a minute of a dark or changing screen). */
static int stop_stock(void) {
    char st[32];
    long age = stock_ui_age_ms();
    if (age >= 0 && age < UI_SETTLE_MS) {
        tgc_log('I', "tgd", "the stock UI started %ld ms ago; waiting %ld ms before stopping it", age,
                (long)UI_SETTLE_MS - age);
        for (long t = age; t < UI_SETTLE_MS; t += 100) {
            if (stop_requested()) return 1;
            tgc_sleep_ms(100);
        }
    }
    if (stop_requested()) return 1;
    plat_service(TG_INIT_UI_SERVICE, 0);
    for (int t = 0; t < TG_LIMIT_STOP_TIMEOUT_MS; t += 100) {
        plat_service_state(TG_INIT_UI_SERVICE, st, sizeof st);
        if (strcmp(st, "running") && strcmp(st, "stopping")) break;
        tgc_sleep_ms(100);
    }
#ifndef TG_HOST
    kill_leftover_ui();
    tgc_sleep_ms(500);
#endif
    return 0;
}

static pid_t spawn_ui(const char *preload, int expected) {
    char ui[TGC_PATH_MAX], exp[16];
    tgc_path(ui, sizeof ui, TG_PATH_UI_BINARY);
    snprintf(exp, sizeof exp, "%d", expected);
    pid_t pid = fork();
    if (pid != 0) return pid;
    /* child: only async-signal-safe-ish calls until exec */
    signal(SIGTERM, SIG_DFL);
    setenv("LD_PRELOAD", preload, 1);
    setenv("TG_EXPECT", exp, 1);
    execl(ui, "dji_glasses", "-g", "-f", (char *)NULL);
    _exit(127);
}

static void write_session(const char *mode, pid_t tgd, pid_t ui, int64_t started, int healthy) {
    char p[TGC_PATH_MAX], line[200];
    runf(p, sizeof p, TG_FILE_SESSION);
    snprintf(line, sizeof line, "mode=%s tgd=%d ui=%d started=%lld healthy=%d\n", mode, (int)tgd, (int)ui,
             (long long)started, healthy);
    tgc_write_str(p, line);
}

static long field(const char *s, const char *key) {
    char k[32];
    snprintf(k, sizeof k, "%s=", key);
    const char *f = strstr(s, k);
    return f ? strtol(f + strlen(k), NULL, 10) : -1;
}

/* Loader report: "pid=<n> loaded=<n> expected=<n> frames=<n> t=<s>" */
static int is_healthy(pid_t child, int expected, char *report, size_t n) {
    char p[TGC_PATH_MAX];
    runf(p, sizeof p, TG_FILE_HEALTH);
    if (tgc_read(p, report, n) <= 0) { snprintf(report, n, "no report from the loader"); return 0; }
    report[strcspn(report, "\n")] = 0;
    return field(report, "pid") == child && field(report, "loaded") == expected &&
           field(report, "expected") == expected;
}

static int daemonize(void) {
    int fds[2];
    if (pipe(fds) < 0) return -1;
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid > 0) {
        char c;
        close(fds[1]);
        ssize_t r = read(fds[0], &c, 1);   /* wait until the child left our session */
        (void)r;
        printf("{\"ok\":true,\"detached\":true,\"pid\":%d}\n", (int)pid);
        fflush(stdout);
        _exit(0);
    }
    close(fds[0]);
    setsid();
    ssize_t w = write(fds[1], "x", 1);
    (void)w;
    close(fds[1]);
    int nul = open("/dev/null", O_RDWR);
    if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); if (nul > 2) close(nul); }
    return 0;
}

/* LD_PRELOAD and the module count from the resolved current version dir (so an install
 * during the session doesn't change what a respawn loads), and the core processes of that version. */
static char *load_version(const idx_t *x, int *expected, tgd_cores *cores, char *real) {
    char cur[TGC_PATH_MAX];
    tgc_path(cur, sizeof cur, TG_PATH_CURRENT);
    if (!realpath(cur, real)) return NULL;
    size_t cap = (size_t)x->npreload * (TGC_PATH_MAX + 1) + 1;
    char *preload = calloc(1, cap);
    if (!preload) return NULL;
    for (int i = 0; i < x->npreload; i++) {
        size_t l = strlen(preload);
        snprintf(preload + l, cap - l, "%s%s/%s", i ? ":" : "", real, x->preload[i]);
    }
    *expected = x->npreload - 1;
    cores_setup(cores, real, x);
    return preload;
}

/* The version lock of the version this tgd binary runs from; not inherited. -1 if none. */
int tgd_version_fd = -1;
/* The lock of the version whose UI, cores and apps run now (inherited by them). It is the same
 * descriptor as tgd_version_fd until a switch that keeps this tgd (the new version's tgd cannot
 * take over): then the binary's version and the loaded one differ and both stay locked. */
static int g_loaded_fd = -1;

/* Hold the version lock of version dir `real` (inherited by the UI, the cores and whatever they
 * start) and name that version in the session lock, which tells install.c what this session runs.
 * Without the lock the session lock names nothing: then no trash counts as unused. */
static int hold_version(const char *real, int lock) {
    const char *name = strrchr(real, '/') ? strrchr(real, '/') + 1 : real;
    int fd = tgc_version_hold(name, 1);
    if (fd < 0) tgc_log('W', "tgd", "cannot hold the version lock of %s: %s", name, strerror(errno));
    if (ftruncate(lock, 0) == 0 && fd >= 0) {
        char line[TGC_PATH_MAX];
        snprintf(line, sizeof line, "%s\n", name);
        ssize_t w = pwrite(lock, line, strlen(line), 0);
        (void)w;
    }
    return fd;
}

/* The session loads version dir `real`: lock it, let go of the lock of the one before unless
 * this tgd binary still runs from that; then that lock is no longer the children's to inherit. */
static void load_lock(const char *real, int lock) {
    int fd = hold_version(real, lock);
    if (g_loaded_fd >= 0 && g_loaded_fd != tgd_version_fd) close(g_loaded_fd);
    else if (g_loaded_fd >= 0 && fd != g_loaded_fd) fcntl(g_loaded_fd, F_SETFD, FD_CLOEXEC);
    g_loaded_fd = fd;
}

/* The first version of this process: the binary is that version's, or (a tgd started from
 * another place) holds the lock of its own version separately. */
static void hold_self(const char *real) {
    char v[128];
    const char *name = strrchr(real, '/') ? strrchr(real, '/') + 1 : real;
    if (tgc_self_version(v, sizeof v) == 0 && strcmp(v, name)) tgd_version_fd = tgc_version_hold(v, 0);
    else tgd_version_fd = g_loaded_fd;
}

static void release_versions(void) {
    if (g_loaded_fd >= 0 && g_loaded_fd != tgd_version_fd) close(g_loaded_fd);
    if (tgd_version_fd >= 0) close(tgd_version_fd);
    g_loaded_fd = tgd_version_fd = -1;
}

/* Switch: run the new version's tgd in this process (same pid; the session lock, stdio and
 * pending stop requests carry over), so nothing of the session runs from the old version any
 * more. Returns only when that version's tgd cannot take over or does not run. */
static void handover(const char *nreal, int lock) {
    char bin[TGC_PATH_MAX], mark[16], fdarg[16], self[TGC_PATH_MAX], real_bin[PATH_MAX];
    snprintf(bin, sizeof bin, "%s/%s", nreal, TG_FILE_HANDOVER);
    if (tgc_read(bin, mark, sizeof mark) <= 0 || atoi(mark) < TGC_HANDOVER) {
        tgc_log('I', "tgd", "the new version's tgd cannot take the session over; this one keeps running");
        return;
    }
    snprintf(bin, sizeof bin, "%s/%s", nreal, TG_FILE_TGD);
    ssize_t sl = readlink("/proc/self/exe", self, sizeof self - 1);
    self[sl > 0 ? sl : 0] = 0;
    if (sl > 0 && realpath(bin, real_bin) && !strcmp(real_bin, self)) return;   /* the same binary: nothing to hand over */
    snprintf(fdarg, sizeof fdarg, "%d", lock);
    sigset_t term, old;
    sigemptyset(&term);
    sigaddset(&term, SIGTERM);
    sigaddset(&term, SIGINT);
    sigprocmask(SIG_BLOCK, &term, &old);   /* pending until the new tgd has its handler */
    if (g_term) {                          /* one that came before the block would be lost by the exec */
        sigprocmask(SIG_SETMASK, &old, NULL);
        return;
    }
    fcntl(lock, F_SETFD, 0);
    if (g_loaded_fd >= 0) fcntl(g_loaded_fd, F_SETFD, FD_CLOEXEC);
    fflush(stdout);
    execl(bin, "tgd", "resume", fdarg, (char *)NULL);
    tgc_log('W', "tgd", "cannot run %s: %s; this tgd keeps running", bin, strerror(errno));
    fcntl(lock, F_SETFD, FD_CLOEXEC);
    if (g_loaded_fd >= 0) fcntl(g_loaded_fd, F_SETFD, 0);
    sigprocmask(SIG_SETMASK, &old, NULL);
}

/* resume >= 0: the session lock of a session that handed itself over to this tgd (handover). */
int cmd_session(int boot, int detach, int resume) {
    const char *mode = boot ? "boot" : "start";
    char p[TGC_PATH_MAX], err[300];
    idx_t x;
    int lock = -1, armed = 0;
    long boot_attempts = -1;   /* boot: the count before this attempt */

    if (detach && daemonize() < 0) return tgd_fail("cannot detach: %s", strerror(errno));
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    signal(SIGPIPE, SIG_IGN);
    if (resume >= 0) {
        sigset_t term;
        sigemptyset(&term);
        sigaddset(&term, SIGTERM);
        sigaddset(&term, SIGINT);
        sigprocmask(SIG_UNBLOCK, &term, NULL);
        lock = resume;
        /* any flock'd regular file would pass the flock below: it has to be run/session.lock itself,
         * and a descriptor that is not leaves a running session alone */
        struct stat fs, ls;
        runf(p, sizeof p, "session.lock");
        if (fstat(lock, &fs) < 0 || stat(p, &ls) < 0 || fs.st_dev != ls.st_dev || fs.st_ino != ls.st_ino) {
            tgc_log('E', "tgd", "resume: %d is not run/session.lock", lock);
            if (!tgc_session_running()) {   /* nobody holds it: the stopped modded UI is not coming back */
                restore_stock("switch failed");
                runf(p, sizeof p, TG_FILE_SESSION);
                unlink(p);
            }
            return 1;
        }
        if (flock(lock, LOCK_EX | LOCK_NB) < 0) {
            /* the old image already stopped the modded UI */
            tgc_log('E', "tgd", "resume: %d is not the session lock", lock);
            restore_stock("switch failed");
            runf(p, sizeof p, TG_FILE_SESSION);
            unlink(p);
            return 1;
        }
        fcntl(lock, F_SETFD, FD_CLOEXEC);
        if (tgd_load_current(&x, err, sizeof err) < 0) {
            tgc_log('E', "tgd", "%s: switch: index: %s", mode, err);
            restore_stock("switch failed");
            runf(p, sizeof p, TG_FILE_SESSION);
            unlink(p);
            return 1;
        }
        if (tgd_tree_ensure(&x, err, sizeof err) != 0) tgc_log('W', "tgd", "%s: %s", mode, err);
        goto resumed;
    }

    /* Every early exit decides what the *next* boot finds: the trigger files
     * were consumed by this boot's upgrade_test, so "leave it" is not an
     * option. Boot start retries when the boot was not ours or failed early;
     * it stops when boot start is off or the ladder is used up. */
    if (boot) {
        /* the domain proves init's handoff; the uptime is what the bypass-key
         * instruction (hold BACK until ...) has to cover */
        char ctx[128] = "", up[32] = "?";
        plat_self_context(ctx, sizeof ctx);
        int fd = open("/proc/uptime", O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            ssize_t r = read(fd, up, sizeof up - 1);
            close(fd);
            up[r > 0 ? r : 0] = 0;
            up[strcspn(up, " \n")] = 0;
            if (!up[0]) snprintf(up, sizeof up, "?");
        }
        tgc_log('I', "tgd", "boot: started in %s, %s s after power-on", ctx[0] ? ctx : "unknown domain", up);
    }
    statef(p, sizeof p, TG_FILE_DISABLED);
    int kill_switch = tgc_exists(p);
    if (kill_switch) {
        tgc_log('I', "tgd", "%s: kill switch on, stock UI", mode);
        if (boot && boot_trigger_remove() < 0)
            tgc_log('W', "tgd", "could not remove the boot trigger");
        if (!detach && !boot) return tgd_fail("kill switch is on (tgd safe off)");
        return 0;
    }
    statef(p, sizeof p, TG_FILE_ARMED);
    armed = tgc_exists(p);
    if (boot && !armed) {
        boot_trigger_remove();
        return 0;
    }
    /* The trigger this boot ran on is gone (the stock reader deleted it before running it):
     * plant the next one at once, before anything that takes time, so a boot that ends early
     * (switched on again from a charger boot) cannot lose it. The exits below that end boot
     * start (firmware change, the attempt ladder) remove it again. */
    if (boot) boot_trigger_ensure();
    if (boot) {
        char why[200];
        if (boot_mode_skip(why, sizeof why)) {
            char line[220];
            tgc_log('I', "tgd", "boot: %s, stock UI", why);
            snprintf(line, sizeof line, "skipped: %s", why);
            set_last_boot(line);
            boot_trigger_ensure();     /* this boot is not ours, the next may be */
            return 0;
        }
    }
    if (tgd_load_current(&x, err, sizeof err) < 0) {
        tgc_log('E', "tgd", "%s: index: %s", mode, err);
        return boot ? 0 : tgd_fail("index: %s", err);
    }
    /* the same tree every time: create what is missing, fix modes and labels */
    int tr = tgd_tree_ensure(&x, err, sizeof err);
    if (tr < 0) {
        tgc_log('E', "tgd", "%s: %s, stock UI", mode, err);
        idx_free(&x);
        return boot ? 0 : tgd_fail("%s", err);
    }
    if (tr > 0) tgc_log('W', "tgd", "%s: %s", mode, err);
    lock = acquire_lock();
    if (lock < 0) {
        idx_free(&x);
        if (boot) boot_trigger_ensure();    /* a manual session holds it, retry next boot */
        return boot ? 0 : tgd_fail("a session is already running");
    }
    /* A stop request from before the lock was ours is stale; from here on one is for this
     * session, also while it still decides or waits for the stock UI (clear_run keeps it). */
    runf(p, sizeof p, TG_FILE_STOP_REQ);
    unlink(p);
    runf(p, sizeof p, TG_FILE_POWER_REQ);
    unlink(p);

    if (boot) {

        char b_now[300], b_inst[300];
        tgd_build_id(b_now, sizeof b_now);
        statef(p, sizeof p, TG_FILE_BUILD);
        if (tgc_read(p, b_inst, sizeof b_inst) <= 0) b_inst[0] = 0;
        b_inst[strcspn(b_inst, "\n")] = 0;
        if (strcmp(b_now, b_inst)) {
            tgc_log('W', "tgd", "boot: firmware build changed since install (%s -> %s), stock UI", b_inst, b_now);
            set_last_boot("skipped: firmware build changed since install");
            boot_trigger_remove();
            idx_free(&x);
            close(lock);
            return 0;
        }

        if (plat_key_bypass(TG_BYPASS_KEY_CODE, BYPASS_POLL_MS)) {
            tgc_log('I', "tgd", "boot: bypass key used, stock UI");
            set_last_boot("bypassed: BACK at power-on");
            boot_trigger_ensure();    /* one boot only: the next one starts us */
            idx_free(&x);
            close(lock);
            return 0;
        }

        statef(p, sizeof p, TG_FILE_ATTEMPTS);
        long attempts = tgc_read_long(p, TG_LIMIT_BOOT_ATTEMPTS_MAX);   /* unreadable = paused */
        if (attempts < 0 || attempts >= TG_LIMIT_BOOT_ATTEMPTS_MAX) {
            tgc_log('W', "tgd", "boot: %ld starts without a healthy UI, boot start paused", attempts);
            set_last_boot("paused: earlier starts never became healthy");
            boot_trigger_remove();
            idx_free(&x);
            close(lock);
            return 0;
        }
        boot_attempts = attempts;
        if (tgc_write_long(p, attempts + 1) < 0) {
            tgc_log('E', "tgd", "boot: cannot count the attempt, stock UI");
            idx_free(&x);
            close(lock);
            return 0;
        }
    }

    /* Plant before touching the UI: a crash during the start then still retries
     * on the next boot, and a manual start repairs a wiped /cache. A failed
     * plant costs the next boot (stock UI), never this one. */
    if (armed && !boot_trigger_present() && boot_trigger_plant() < 0)
        tgc_log('W', "tgd", "%s: boot trigger not planted; the next boot is the stock UI", mode);

resumed:;
    char real[PATH_MAX];
    int expected = 0;
    tgd_cores cores;
    char *preload = load_version(&x, &expected, &cores, real);
    idx_free(&x);
    if (!preload) {
        tgc_log('E', "tgd", "%s: cannot resolve %s", mode, TG_PATH_CURRENT);
        if (resume >= 0) {
            restore_stock("switch failed");
            runf(p, sizeof p, TG_FILE_SESSION);
            unlink(p);
            close(lock);
            return 1;
        }
        return boot ? 0 : tgd_fail("cannot resolve current version");
    }
    /* every boot gate has passed: permissive from here, or no session */
    if (boot && selinux_boot_permissive() < 0) {
        tgc_log('W', "tgd", "boot: SELinux switch failed, stock UI");
        statef(p, sizeof p, TG_FILE_ATTEMPTS);
        tgc_write_long(p, boot_attempts);    /* nothing ran: not an attempt */
        set_last_boot("skipped: SELinux switch failed");
        free(preload);
        close(lock);
        return 0;
    }
    load_lock(real, lock);
    hold_self(real);

    if (!detach && !boot && resume < 0) {
        /* foreground start from a shell: report before blocking */
        printf("{\"ok\":true,\"started\":true}\n");
        fflush(stdout);
    }

    if (resume >= 0) {
        clear_child_files();
        tgc_log('I', "tgd", "%s: switched to %s (%d module(s))", mode, strrchr(real, '/') + 1, expected);
    } else {
        clear_run();
        tgc_log('I', "tgd", "%s: starting dji_glasses with %d module(s)", mode, expected);
        if (stop_stock()) {
            /* stopped before anything was taken over: the stock UI simply stays */
            runf(p, sizeof p, TG_FILE_STOP_REQ);
            unlink(p);
            tgc_log('I', "tgd", "%s: stop requested before the stock UI was stopped; it stays", mode);
            if (boot && boot_attempts >= 0) {
                statef(p, sizeof p, TG_FILE_ATTEMPTS);
                tgc_write_long(p, boot_attempts);    /* nothing ran: not an attempt */
                set_last_boot("stopped before the start");
            }
            if (boot && !g_term) usb_mode_start();   /* the USB mode does not depend on the mods */
            free(preload);
            release_versions();
            close(lock);
            return 0;
        }
    }

    pid_t self = getpid();
    int64_t window_start = tgc_mono_ms(), started;
    int crashes = 0, healthy = 0, rc = 0;
    /* boot: a healthy start still counts as an attempt until it has run this
     * long. A failure that only shows minutes later (a kernel panic from a
     * wedged TEE call, ~2 min after the UI was killed) then still
     * moves the ladder, so it cannot turn into a reboot loop. 0 = not pending. */
    int64_t boot_ok_at = 0;
    pid_t child = spawn_ui(preload, expected);
    started = tgc_mono_ms();
    write_session(mode, self, child, tgc_now_ms(), 0);
    cores_poll(&cores);    /* hub and link after the UI: they never delay the UI's start */
    if (boot) usb_mode_start();   /* after every boot gate (BACK bypass included); detached */

    for (;;) {
        tgc_sleep_ms(200);
        cores_poll(&cores);
        if (boot_ok_at && tgc_mono_ms() >= boot_ok_at) {
            boot_ok_at = 0;
            statef(p, sizeof p, TG_FILE_ATTEMPTS);
            tgc_write_long(p, 0);
            set_last_boot("ok");
            tgc_log('I', "tgd", "boot: stable for %ld s, attempts reset", BOOT_STABLE_MS / 1000);
        }
        runf(p, sizeof p, TG_FILE_POWER_REQ);
        char action[16] = "";
        long action_len = tgc_read(p, action, sizeof action);
        int power = action_len > 0 &&
                    (!strcmp(action, "reboot\n") || !strcmp(action, "off\n"));
        int power_off = power && !strcmp(action, "off\n");
        if (action_len >= 0) {
            if (action_len > 0 && !power)
                tgc_log('W', "tgd", "ignoring invalid power request");
            unlink(p);
        }
        runf(p, sizeof p, TG_FILE_STOP_REQ);
        if (g_term || power || tgc_exists(p)) {
            unlink(p);
            if (!g_term && !power) tgc_log('I', "tgd", "%s: stop requested", mode);
            cores_term_link(&cores);  /* no app starts from a host from here on */
            stop_apps();       /* before the hub (they are its clients) and the UI */
            cores_term(&cores);    /* the hub stops its hardware while the UI is handed back */
            /* Not a failed start: a host's request (someone is in control), or init's SIGTERM
             * after a healthy start (switched off early). A panic or a hard reset sends nothing,
             * so those stay counted. */
            if (!g_term && !power) let_ui_settle(proc_age_ms(child), "the modded UI");
            int from_host = !g_term;
            if (boot && (boot_ok_at || (from_host && !healthy))) {
                boot_ok_at = 0;
                statef(p, sizeof p, TG_FILE_ATTEMPTS);
                tgc_write_long(p, 0);
                set_last_boot(from_host ? "ok (stopped from a host)" : "ok (shut down before the stable period)");
            }
            /* Init kills a host-started session without SIGTERM (measured), so our part stops
             * above; the UI stays and takes the shutdown like the stock one. */
            if (power && (power_off ? tgd_power_off() : tgd_power_reboot()) == 0) break;
            kill_child(child);
            restore_stock("session stopped");
            break;
        }
        /* switch (a host installed a new version while this session ran): the new version's
         * UI, hub and apps, without the stock UI in between, so no stock UI has to settle
         * first; tgd itself hands over to the new version's tgd (handover). */
        runf(p, sizeof p, TG_FILE_SWITCH_REQ);
        if (tgc_exists(p)) {
            unlink(p);
            idx_t nx;
            char nreal[PATH_MAX];
            int nexp = 0;
            tgd_cores ncores;
            char *npre = NULL;
            if (tgd_load_current(&nx, err, sizeof err) == 0) {
                char terr[300] = "";
                if (tgd_tree_ensure(&nx, terr, sizeof terr) != 0) tgc_log('W', "tgd", "%s: %s", mode, terr);
                npre = load_version(&nx, &nexp, &ncores, nreal);
                idx_free(&nx);
            }
            if (!npre) {
                tgc_log('E', "tgd", "%s: switch: cannot load the installed version (%s); this one keeps running", mode, err);
                continue;
            }
            tgc_log('I', "tgd", "%s: switching to %s (%d module(s))", mode, strrchr(nreal, '/') + 1, nexp);
            let_ui_settle(proc_age_ms(child), "the modded UI");
            cores_term_link(&cores);
            stop_apps();
            cores_term(&cores);
            kill_child(child);
            cores_finish(&cores);
            if (boot) {
                /* the boot itself went fine; what follows is a host's update */
                if (boot_ok_at || !healthy) {
                    boot_ok_at = 0;
                    statef(p, sizeof p, TG_FILE_ATTEMPTS);
                    tgc_write_long(p, 0);
                    set_last_boot("ok (updated from a host)");
                }
                boot = 0;
                mode = "start";
            }
            if (!g_term) handover(nreal, lock);
            /* this tgd keeps running: its binary stays the old version's, so it keeps that lock */
            load_lock(nreal, lock);
            free(preload);
            preload = npre;
            expected = nexp;
            cores = ncores;
            clear_child_files();
            crashes = 0;
            window_start = tgc_mono_ms();
            child = spawn_ui(preload, expected);
            started = tgc_mono_ms();
            healthy = 0;
            write_session(mode, self, child, tgc_now_ms(), 0);
            cores_poll(&cores);
            continue;
        }
        /* reload (the settings app changed a mod's config): a fresh UI, not a crash */
        runf(p, sizeof p, TG_FILE_RELOAD_REQ);
        if (tgc_exists(p)) {
            unlink(p);
            tgc_log('I', "tgd", "%s: reloading the UI (settings changed)", mode);
            let_ui_settle(proc_age_ms(child), "the modded UI");
            stop_apps();
            kill_child(child);
            clear_child_files();
            child = spawn_ui(preload, expected);
            started = tgc_mono_ms();
            healthy = 0;
            write_session(mode, self, child, tgc_now_ms(), 0);
            continue;
        }
        int status;
        pid_t r = waitpid(child, &status, WNOHANG);
        if (r == child) {
            char why[64];
            describe(status, why, sizeof why);
            stop_apps();   /* the next UI (modded or stock) needs the display back */
            runf(p, sizeof p, TG_FILE_RESTART_REQ);
            if (tgc_exists(p)) {
                unlink(p);
                tgc_log('I', "tgd", "dji_glasses %s on request, restarting", why);
            } else {
                record_crash(why);
                if (tgc_mono_ms() - window_start > TG_LIMIT_CRASH_WINDOW_S * 1000LL) {
                    window_start = tgc_mono_ms();
                    crashes = 0;
                }
                if (++crashes >= TG_LIMIT_CRASH_MAX) {
                    cores_term(&cores);
                    restore_stock("crash loop");
                    if (boot && (!healthy || boot_ok_at)) boot_failed("failed: crash loop");
                    rc = 1;
                    break;
                }
                tgc_sleep_ms((int)RESPAWN_MS);
            }
            clear_child_files();
            child = spawn_ui(preload, expected);
            started = tgc_mono_ms();
            healthy = 0;
            write_session(mode, self, child, tgc_now_ms(), 0);
            continue;
        }
        if (!healthy && tgc_mono_ms() - started >= HEALTH_CHECK_MS) {
            char report[300];
            if (is_healthy(child, expected, report, sizeof report)) {
                healthy = 1;
                /* a crash recorded before is history now (the log keeps it): hosts show
                 * last_crash for as long as it exists */
                statef(p, sizeof p, TG_FILE_LAST_CRASH);
                unlink(p);
                write_session(mode, self, child, tgc_now_ms(), 1);
                tgc_log('I', "tgd", "%s: healthy (%s)", mode, report);
                if (boot && !boot_ok_at) {
                    boot_ok_at = tgc_mono_ms() + BOOT_STABLE_MS;
                    set_last_boot("healthy, not yet stable (still counted as an attempt)");
                }
            } else {
                char why[400];
                snprintf(why, sizeof why, "not healthy after %ld s (%s)", HEALTH_CHECK_MS / 1000, report);
                record_crash(why);
                cores_term_link(&cores);
                stop_apps();
                cores_term(&cores);
                kill_child(child);
                restore_stock("not healthy");
                if (boot) boot_failed("failed: not healthy");
                rc = 1;
                break;
            }
        }
    }
    cores_finish(&cores);  /* after the stock UI is back; bounded */
    free(preload);
    runf(p, sizeof p, TG_FILE_SESSION);
    unlink(p);
    release_versions();   /* first: a stopped session holds no version */
    close(lock);
    return rc;
}
