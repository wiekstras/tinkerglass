// SPDX-License-Identifier: AGPL-3.0-or-later
/* The bridge's session over a socketpair standing in for the USB video interface, with fake
 * sources: a stale HELO accepted first still lets the current PC start (also when that HELO's
 * QUIT came with it, or asked for the same stream in other words), a request the bridge cannot
 * serve is refused, a second request with other settings ends the session. Taking the interface
 * waits for a holder still naming itself, the interface goes back when the ready marker cannot be
 * written, and STAT's interval ends when the source's counters were read. */
#define _GNU_SOURCE
#include <assert.h>
#include <limits.h>
#include <signal.h>
/* TG_TEST_STUCK_KIDS: the bridge's TERM and KILL to another process do not arrive, as for a session process stuck in the kernel */
static int stuck_kill(pid_t pid, int sig);
#define kill stuck_kill
#define main bridge_main
#include "../bridge/screencast_bridge.c"
#undef main
#undef kill
static int stuck_kill(pid_t pid, int sig) {
    if (getenv("TG_TEST_STUCK_KIDS") && pid > 1 && pid != getpid() && (sig == SIGTERM || sig == SIGKILL)) return 0;
    return kill(pid, sig);
}

/* ---- fake sources and interface ---- */
static int g_restarts;
static uint32_t g_au_n;

int liveview_open(char *why, size_t n) { (void)why; (void)n; return 0; }
int liveview_next(au_t *out, int ms) {
    usleep((useconds_t)(ms < 5 ? ms : 5) * 1000);
    static const uint8_t key[] = { 0, 0, 0, 1, 0x67, 1, 2, 3 };
    out->data = malloc(sizeof key);
    memcpy(out->data, key, sizeof key);
    out->n = sizeof key;
    out->pts_us = now_us();
    out->key = 1;
    g_au_n++;
    return 1;
}
static uint64_t g_sample_age;            /* how long ago the fake counters were read */
void liveview_counters(lv_counters_t *c) { memset(c, 0, sizeof *c); c->t = now_us() - g_sample_age; }
void liveview_restart(void) { g_restarts++; }
void liveview_close(void) {}
int drone_open(int scale, int fps, char *why, size_t n) { (void)scale; (void)fps; (void)why; (void)n; return 0; }
int drone_next(dframe_t *out, int ms) {
    usleep((useconds_t)(ms < 5 ? ms : 5) * 1000);
    out->w = 720;
    out->h = 540;
    out->n = 720u * 540 * 3 / 2;
    out->data = calloc(1, out->n);
    out->pts_us = now_us();
    return 1;
}
void drone_counters(lv_counters_t *c) { memset(c, 0, sizeof *c); c->t = now_us(); }
void drone_close(void) {}
int bulk_ready(void) { return 1; }
static int g_busy;                      /* bulk_open says EBUSY this many times, naming g_busy_by */
static const char *g_busy_by = "";
static int g_iface = -1;                /* then gives this, or fails */
static int g_opens, g_closes;
int bulk_open(const char *who, char *holder, size_t holder_n) {
    (void)who;
    g_opens++;
    if (g_busy) {
        g_busy--;
        snprintf(holder, holder_n, "%s", g_busy_by);
        errno = EBUSY;
        return -1;
    }
    if (g_iface < 0) errno = ENODEV;
    return g_iface;
}
static int g_signal_ok;                 /* bulk_signal_holder reports a signal sent through the pidfd */
int bulk_signal_holder(const char *who, const char *holder, int sig) { (void)who; (void)holder; (void)sig; return g_signal_ok; }
int bulk_drain(int ms) { (void)ms; return 0; }
void bulk_close(void) { g_closes++; }

/* ---- the PC side ---- */
static int g_pc;
static uint8_t g_batch[256];           /* records held back to go out in one write */
static size_t g_batch_n;
static int g_batching;

static void pc_send(const char tag[4], const uint32_t *v, int n) {
    uint8_t b[64];
    put32(b, (uint32_t)(4 + 4 * n));
    memcpy(b + 4, tag, 4);
    for (int i = 0; i < n; i++) put32(b + 8 + 4 * i, v[i]);
    if (g_batching) {
        assert(g_batch_n + (size_t)(8 + 4 * n) <= sizeof g_batch);
        memcpy(g_batch + g_batch_n, b, (size_t)(8 + 4 * n));
        g_batch_n += (size_t)(8 + 4 * n);
        return;
    }
    assert(write(g_pc, b, (size_t)(8 + 4 * n)) == 8 + 4 * n);
}

static void pc_flush(void) {
    assert(write(g_pc, g_batch, g_batch_n) == (ssize_t)g_batch_n);
    g_batch_n = 0;
    g_batching = 0;
}

static void helo(uint32_t nonce, uint32_t pixfmt, uint32_t scale, uint32_t fps) {
    const uint32_t v[5] = { SCREENCAST_VERSION, nonce, pixfmt, scale, fps };
    pc_send("HELO", v, 5);
}

static void read_exact(void *buf, size_t n) {
    uint8_t *p = buf;
    while (n) {
        ssize_t r = read(g_pc, p, n);
        assert(r > 0);
        p += r;
        n -= (size_t)r;
    }
}

/* the next record: its tag, its body in `body` (NUL-terminated), its length */
static size_t next_record(char tag[5], uint8_t *body, size_t cap) {
    uint8_t h[8];
    read_exact(h, 8);
    size_t n = get32(h) - 4;
    memcpy(tag, h + 4, 4);
    tag[4] = 0;
    uint8_t *tmp = malloc(n + 1);
    read_exact(tmp, n);
    memcpy(body, tmp, n < cap - 1 ? n : cap - 1);
    body[n < cap - 1 ? n : cap - 1] = 0;
    free(tmp);
    return n;
}

static void *run_session(void *unused) { (void)unused; session(NULL); return NULL; }

static pthread_t start(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    g_cfd = sv[0];
    g_pc = sv[1];
    atomic_store(&g_stop, 0);
    g_end[0] = 0;
    g_rx_n = 0;
    g_broken = 0;
    g_restarts = 0;
    pthread_t t;
    assert(pthread_create(&t, NULL, run_session, NULL) == 0);
    return t;
}

static void finish(pthread_t t) {
    pthread_join(t, NULL);
    close(g_cfd);
    close(g_pc);
}

/* reads up to DONE; the reason, and how many FRAM records came after INFO(nonce) (-1: no such INFO) */
static const char *until_done(uint32_t nonce, int *frames_after) {
    static uint8_t body[512];
    char tag[5];
    int seen = 0;
    *frames_after = 0;
    for (;;) {
        next_record(tag, body, sizeof body);
        if (!strcmp(tag, "INFO") && get32(body + 4) == nonce) seen = 1;
        else if (!strcmp(tag, "FRAM") && seen && ++*frames_after == 3) pc_send("QUIT", NULL, 0);
        else if (!strcmp(tag, "DONE")) { if (!seen) *frames_after = -1; return (const char *)body; }
    }
}

/* a USB bridge stuck where SIGTERM does not end it (DJI's library): it holds bridge.lock and says it serves USB */
static int hold_usb(void) {
    signal(SIGTERM, SIG_IGN);
    int fd = open(tmp_path(TG_FILE_SCREENCAST_LOCK), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    struct flock claim = { .l_type = F_WRLCK, .l_whence = SEEK_SET };
    if (fd < 0 || fcntl(fd, F_SETLK, &claim) < 0 || ftruncate(fd, 0) < 0 || pwrite(fd, "usb\n", 4, 0) != 4) return 1;
    close(open(tmp_path("held"), O_WRONLY | O_CREAT | O_CLOEXEC, 0644));
    for (;;) pause();
}

static atomic_int g_usb_done, g_usb_rc;
static void *run_usb(void *unused) { (void)unused; atomic_store(&g_usb_rc, serve_usb()); atomic_store(&g_usb_done, 1); return NULL; }

/* the interface: a holder that has not named itself yet is waited for, a named one other than us is not */
static void interface_tests(void) {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    g_iface = sv[0];
    g_busy = 3;
    g_busy_by = "";
    g_opens = 0;
    assert(take_interface() == sv[0] && g_opens == 4);
    /* a signalled holder is named in the log when the interface comes free; the log is the file vlog writes under its quota */
    char ldir[] = "/tmp/screencast-takeover-XXXXXX";
    assert(mkdtemp(ldir));
    snprintf(g_log_path, sizeof g_log_path, "%s/bridge.log", ldir);
    assert((g_log = fopen(g_log_path, "we")));
    g_quota = mmap(NULL, sizeof *g_quota, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(g_quota != MAP_FAILED);
    atomic_store(&g_quota->window_ms, (long long)(now_us() / 1000));
    g_signal_ok = 1;
    g_busy = 2;
    g_busy_by = "screencast (pid 7, start 77)";
    assert(take_interface() == sv[0]);
    g_signal_ok = 0;
    char logged[512] = "";
    FILE *lf = fopen(g_log_path, "re");
    assert(lf);
    size_t got = fread(logged, 1, sizeof logged - 1, lf);
    fclose(lf);
    logged[got] = 0;
    assert(strstr(logged, "asking the running Screen Cast bridge (screencast (pid 7, start 77))"));
    assert(strstr(logged, "took the USB video interface from the Screen Cast bridge screencast (pid 7, start 77), signalled through its pidfd"));
    fclose(g_log);
    g_log = NULL;
    munmap(g_quota, sizeof *g_quota);
    g_quota = NULL;
    unlink(g_log_path);
    rmdir(ldir);
    g_busy = 1000;
    g_busy_by = "pcdisplay (pid 9, start 9)";
    g_opens = 0;
    assert(take_interface() == -1 && g_opens == 2);
    g_busy = 1000;
    g_busy_by = "";
    uint64_t t0 = now_us();
    assert(take_interface() == -1 && now_us() - t0 < 3000000u);
    g_busy = 0;

    /* no ready marker (its temporary file cannot be made): the interface goes back at once, not after FIRST_CLIENT_S */
    char dir[] = "/tmp/screencast-ready-XXXXXX";
    assert(mkdtemp(dir));
    setenv("TG_RUN_DIR", dir, 1);
    char blocker[320];
    snprintf(blocker, sizeof blocker, "%s.tmp", tmp_path(TG_FILE_APP_READY));
    assert(mkdir(blocker, 0755) == 0);
    g_closes = 0;
    pthread_t t;
    assert(pthread_create(&t, NULL, run_usb, NULL) == 0);
    for (int i = 0; i < 300 && !atomic_load(&g_usb_done); i++) usleep(10000);
    assert(atomic_load(&g_usb_done));
    pthread_join(t, NULL);
    assert(atomic_load(&g_usb_rc) == 1 && g_closes == 1);
    rmdir(blocker);
    rmdir(dir);
    unsetenv("TG_RUN_DIR");
    close(sv[0]);
    close(sv[1]);
    g_iface = -1;
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "--serve")) return bridge_main(argc - 1, argv + 1);
    if (argc > 1 && !strcmp(argv[1], "--hold-usb")) return hold_usb();
    signal(SIGPIPE, SIG_IGN);
    int frames;

    interface_tests();

    /* a stale HELO first: the current PC still gets its INFO, and the liveview restarts at a key frame */
    pthread_t t = start();
    helo(111, SCREENCAST_PIXFMT_H264, 0, 0);
    helo(222, SCREENCAST_PIXFMT_H264, 0, 0);
    const char *why = until_done(222, &frames);
    finish(t);
    assert(frames >= 3 && g_restarts == 1);
    assert(!strcmp(why, "the PC quit"));

    /* the default format (0, H.264) with drone controls is refused, not silently served */
    t = start();
    helo(333, 0, 2, 10);
    why = until_done(333, &frames);
    finish(t);
    assert(frames == 0 && strstr(why, "scale and fps must be 0"));

    /* a later HELO with other settings ends the session */
    t = start();
    helo(444, SCREENCAST_PIXFMT_NV12, 2, 10);
    char tag[5];
    uint8_t body[64];
    next_record(tag, body, sizeof body);
    assert(!strcmp(tag, "INFO") && get32(body + 4) == 444 && get32(body + 8) == 720 && get32(body + 12) == 540);
    helo(555, SCREENCAST_PIXFMT_H264, 0, 0);
    why = until_done(555, &frames);
    finish(t);
    assert(frames == 0 && strstr(why, "other settings"));   /* the current PC sees the reason, not a silence */

    /* a stale NV12 HELO with the defaults, then the current PC asking for them by value: the same stream */
    t = start();
    helo(666, SCREENCAST_PIXFMT_NV12, 0, 0);
    helo(777, SCREENCAST_PIXFMT_NV12, 2, 30);
    why = until_done(777, &frames);
    finish(t);
    assert(frames >= 3 && !strcmp(why, "the PC quit"));

    /* an earlier session's HELO and its QUIT, then the current HELO, all in one read: the QUIT is not the current PC's */
    t = start();
    g_batching = 1;
    helo(888, SCREENCAST_PIXFMT_H264, 0, 0);
    pc_send("QUIT", NULL, 0);
    helo(999, SCREENCAST_PIXFMT_H264, 0, 0);
    pc_flush();
    why = until_done(999, &frames);
    finish(t);
    assert(frames >= 3 && !strcmp(why, "the PC quit"));

    /* the log past its cap, written by the bridge and a session process that inherited it: each rotation moves a
     * full log to .1, never the file another process has just reopened */
    char dir[] = "/tmp/screencast-rotate-XXXXXX";
    assert(mkdtemp(dir));
    snprintf(g_log_path, sizeof g_log_path, "%s/bridge.log", dir);
    assert((g_log = fopen(g_log_path, "we")));
    g_quota = mmap(NULL, sizeof *g_quota, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(g_quota != MAP_FAILED);
    atomic_store(&g_quota->window_ms, (long long)(now_us() / 1000));
    atomic_store(&g_quota->lines, INT_MIN);         /* no quota here: lines enough for several rotations */
    pid_t kid = fork();
    assert(kid >= 0);
    for (int i = 0; i < 1500; i++) vlog("%s %d %0400d", kid ? "bridge" : "session", i, 0);
    if (!kid) _exit(0);
    int st;
    assert(waitpid(kid, &st, 0) == kid && WIFEXITED(st) && !WEXITSTATUS(st));
    char prev[320];
    snprintf(prev, sizeof prev, "%s.1", g_log_path);
    struct stat cur, old;
    assert(stat(g_log_path, &cur) == 0 && stat(prev, &old) == 0);
    assert(old.st_size > TG_LIMIT_LOG_BYTES && cur.st_size <= TG_LIMIT_LOG_BYTES + 1024);
    /* a .1 that cannot be replaced: the log stops at its cap instead of growing on */
    unlink(prev);
    assert(mkdir(prev, 0755) == 0);
    for (int i = 0; i < 1500; i++) vlog("bridge %d %0400d", i, 0);
    assert(!g_log && stat(g_log_path, &cur) == 0 && cur.st_size <= TG_LIMIT_LOG_BYTES + 1024);
    rmdir(prev);
    unlink(g_log_path);
    rmdir(dir);

    /* STAT covers the interval up to when the counters were read, not up to when it went out */
    g_sample_age = 300000;
    t = start();
    helo(1010, SCREENCAST_PIXFMT_H264, 0, 0);
    for (;;) {
        uint8_t b[64];
        next_record(tag, b, sizeof b);
        if (strcmp(tag, "STAT")) continue;
        uint64_t at = (uint64_t)get32(b) << 32 | get32(b + 4);
        assert(now_us() - at >= g_sample_age);
        break;
    }
    pc_send("QUIT", NULL, 0);
    why = until_done(1010, &frames);
    finish(t);
    g_sample_age = 0;

    puts("screencast bridge ok");
    return 0;
}
