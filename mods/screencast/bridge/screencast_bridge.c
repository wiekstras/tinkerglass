// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * screencast_bridge — goggles side of Screen Cast: the drone's video to a PC over USB.
 *
 *   dji_media_server ── liveview channel (MDC, H.264) ──► liveview.c ──┐
 *   dji_media_server ── wireless-decoder channel (MDC, NV12) ─► drone.c ┴─► send
 *                                                                          │
 *                                                      tinkerglass USB video interface
 *
 * Started by a launch request (tg screencast, the web panel, both through the control link)
 * or from the More menu. It takes the video interface (device/lib/usbvideo: one program at a
 * time; an older Screen Cast bridge is asked to exit, PC Display is not), writes its pid to
 * $TG_RUN_DIR/ready, serves one PC and exits: when that PC leaves, or when none says HELO
 * within FIRST_CLIENT_S. The source runs only while the PC is there. The bridge leaves the
 * display alone; it writes only its run dir. Wire format: bridge.h.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "bridge.h"
#include "tg_contract.h"

#define FIRST_CLIENT_S TG_LIMIT_SCREENCAST_FIRST_CLIENT_S      /* a PC says HELO within this, else the interface goes back */
#define TAKEOVER_S TG_LIMIT_SCREENCAST_TAKEOVER_S              /* an older Screen Cast bridge has this long to exit */
#define SEND_STALL_MS TG_LIMIT_SCREENCAST_SEND_STALL_MS        /* the PC stopped reading: the session ends */
#define DRONE_DEFAULT_SCALE 2
#define DRONE_DEFAULT_FPS 30

static FILE *g_log;
static char g_log_path[256];
static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;
static volatile sig_atomic_t g_exit;
static atomic_int g_stop;              /* the session ends */
static char g_end[160];                /* why (first reason wins) */
static int g_cfd = -1;
static int g_live_used;                /* DJI's client library ran in this process */

uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

const char *tmp_path(const char *name) {
    static char p[4][256];
    static int i;
    const char *d = getenv("TG_RUN_DIR");
    char *out = p[i++ & 3];
    snprintf(out, sizeof p[0], "%s/%s", d && *d ? d : TG_PATH_RUN "/screencast", name);
    return out;
}

void vlog(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g_log_mu);
    fprintf(stderr, "[screencast] %s\n", buf);
    if (g_log) {
        fprintf(g_log, "%llu %s\n", (unsigned long long)(now_us() / 1000), buf);
        fflush(g_log);
        /* a cast of hours must not fill /data (I7): past the cap the log moves to .1 */
        if (ftell(g_log) > TG_LIMIT_LOG_BYTES) {
            char prev[300];
            snprintf(prev, sizeof prev, "%s.1", g_log_path);
            fclose(g_log);
            rename(g_log_path, prev);
            g_log = fopen(g_log_path, "we");
        }
    }
    pthread_mutex_unlock(&g_log_mu);
}

static void on_signal(int sig) { (void)sig; g_exit = 1; atomic_store(&g_stop, 1); }
int stopping(void) { return g_exit; }

/* ---- records ------------------------------------------------------------------------------ */

static void put32(uint8_t *p, uint32_t v) { v = htonl(v); memcpy(p, &v, 4); }
static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return ntohl(v); }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)(v >> 32)); put32(p + 4, (uint32_t)v); }

static int write_all(const void *data, size_t n) {
    const uint8_t *p = data;
    uint64_t deadline = now_us() + SEND_STALL_MS * 1000ull;
    while (n) {
        ssize_t w = send(g_cfd, p, n, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (w > 0) { p += w; n -= (size_t)w; deadline = now_us() + SEND_STALL_MS * 1000ull; continue; }
        if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) return -1;
        uint64_t t = now_us();
        if (t >= deadline || g_exit) return -1;
        struct pollfd pf = { g_cfd, POLLOUT, 0 };
        poll(&pf, 1, (int)((deadline - t) / 1000) + 1);
    }
    return 0;
}

/* A record that went out in part leaves the PC mid-record: nothing may follow it, not even DONE. */
static int g_broken;

/* one record: tag, a fixed head, then data */
static int send_record(const char tag[4], const uint8_t *head, size_t head_n, const uint8_t *data, size_t data_n) {
    if (g_broken) return -1;
    uint8_t pre[8];
    put32(pre, (uint32_t)(4 + head_n + data_n));
    memcpy(pre + 4, tag, 4);
    if (write_all(pre, sizeof pre) < 0 || (head_n && write_all(head, head_n) < 0) || (data_n && write_all(data, data_n) < 0)) {
        g_broken = 1;
        return -1;
    }
    return 0;
}

static void send_done(const char *why) {
    send_record("DONE", (const uint8_t *)why, strlen(why), NULL, 0);
}

/* bytes from the PC, buffered: rx_more adds what arrives within ms (1), nothing (0), or the
 * stream ended (-1) */
static uint8_t g_rx[4096];
static size_t g_rx_n;

static int rx_more(int ms) {
    if (g_rx_n == sizeof g_rx) return -1;
    struct pollfd pf = { g_cfd, POLLIN, 0 };
    int r = poll(&pf, 1, ms);
    if (r < 0) return errno == EINTR ? 0 : -1;
    if (r == 0) return 0;
    ssize_t n = recv(g_cfd, g_rx + g_rx_n, sizeof g_rx - g_rx_n, 0);
    if (n < 0) return errno == EINTR || errno == EAGAIN ? 0 : -1;
    if (n == 0) return -1;
    g_rx_n += (size_t)n;
    return 1;
}

static void rx_drop(size_t n) {
    memmove(g_rx, g_rx + n, g_rx_n - n);
    g_rx_n -= n;
}

/* Skip the bytes before a HELO (an earlier session's leftovers); its body, or -1. */
static int await_hello(uint8_t body[SCREENCAST_HELO_BODY], uint64_t deadline) {
    static const uint8_t magic[8] = { 0, 0, 0, 4 + SCREENCAST_HELO_BODY, 'H', 'E', 'L', 'O' };
    size_t skipped = 0;
    while (!g_exit) {
        size_t at = 0;
        while (at + sizeof magic <= g_rx_n && memcmp(g_rx + at, magic, sizeof magic)) at++;
        if (at + sizeof magic <= g_rx_n) {               /* a whole magic: the bytes before it are stale */
            if (at) { skipped += at; rx_drop(at); }
            if (sizeof magic + SCREENCAST_HELO_BODY <= g_rx_n) {
                memcpy(body, g_rx + sizeof magic, SCREENCAST_HELO_BODY);
                rx_drop(sizeof magic + SCREENCAST_HELO_BODY);
                if (skipped) vlog("skipped %zu bytes before HELO", skipped);
                return 0;
            }
        } else if (g_rx_n >= sizeof magic) {             /* keep a partial magic */
            size_t keep = sizeof magic - 1;
            skipped += g_rx_n - keep;
            rx_drop(g_rx_n - keep);
        }
        uint64_t t = now_us();
        if (t >= deadline) return -1;
        if (rx_more((int)((deadline - t) / 1000) + 1) < 0) return -1;
    }
    return -1;
}

/* A complete record from the buffer: 1 (tag, body), 0 not yet, -1 malformed. */
static int rx_record(char tag[4], uint8_t *body, size_t cap, size_t *len) {
    if (g_rx_n < 8) return 0;
    uint32_t n = get32(g_rx);
    if (n < 4 || n - 4 > cap) return -1;
    if (g_rx_n < 4 + (size_t)n) return 0;
    memcpy(tag, g_rx + 4, 4);
    *len = n - 4;
    memcpy(body, g_rx + 8, *len);
    rx_drop(4 + n);
    return 1;
}

/* ---- the session ---------------------------------------------------------------------------- */

static int g_fps;
static uint32_t g_pixfmt;
static int g_scale;                    /* the drone source: 1, 2 or 4 */
static int g_w, g_h;                   /* the drone source: the size of its frames */
static dframe_t g_first;               /* the drone source: the frame INFO was made from, sent first */

static void end_session(const char *why) {
    if (!g_end[0]) snprintf(g_end, sizeof g_end, "%s", why);
    atomic_store(&g_stop, 1);
}

/* what one interval of a session sent, for the STAT record */
typedef struct {
    uint64_t due, lag, wmax, in0, drop0;
    uint32_t sent, bytes, minb, maxb, keys;
} acc_t;

/* t: when in and dropped were sampled, so the interval and the counter deltas start together */
static void acc_reset(acc_t *a, uint64_t t, uint64_t in, uint64_t dropped) {
    memset(a, 0, sizeof *a);
    a->due = t + 1000000u;
    a->in0 = in;
    a->drop0 = dropped;
}

static void acc_frame(acc_t *a, size_t n, int key, uint64_t lag, uint64_t write_us) {
    a->minb = a->sent && a->minb < n ? a->minb : (uint32_t)n;
    if (n > a->maxb) a->maxb = (uint32_t)n;
    a->sent++;
    a->bytes += (uint32_t)n;
    a->keys += (uint32_t)key;
    a->lag += lag;
    if (write_us > a->wmax) a->wmax = write_us;
}

/* once a second, from the source's running totals; the interval ends when they were read, so a
 * callback after that is in the next one */
static int stat_send(acc_t *a, const lv_counters_t *c) {
    uint64_t t = c->t, in = c->callbacks, dropped = c->dropped;
    uint32_t queue = c->queue;
    if (t < a->due) return 0;
    uint8_t b[SCREENCAST_STAT_BODY];
    uint32_t ms = (uint32_t)((t - (a->due - 1000000u)) / 1000u);
    put64(b, t);
    put32(b + 8, ms);
    put32(b + 12, (uint32_t)(in - a->in0));
    put32(b + 16, a->sent);
    put32(b + 20, (uint32_t)(dropped - a->drop0));
    put32(b + 24, queue);
    put32(b + 28, a->bytes);
    put32(b + 32, a->minb);
    put32(b + 36, a->maxb);
    put32(b + 40, a->keys);
    put32(b + 44, a->sent ? (uint32_t)(a->lag / a->sent) : 0);
    put32(b + 48, (uint32_t)a->wmax);
    int r = send_record("STAT", b, sizeof b, NULL, 0);
    acc_reset(a, t, in, dropped);
    return r;
}

static int send_info(uint32_t nonce, int w, int h) {
    uint8_t info[SCREENCAST_INFO_BODY];
    put32(info, SCREENCAST_VERSION);
    put32(info + 4, nonce);
    put32(info + 8, (uint32_t)w);
    put32(info + 12, (uint32_t)h);
    put32(info + 16, (uint32_t)g_fps);
    put32(info + 20, g_pixfmt);
    return send_record("INFO", info, sizeof info, NULL, 0);
}

/* A HELO after the accepted one: its PC skips everything before the INFO with its nonce, so a
 * stale HELO accepted first would leave the current PC waiting. A request for the same stream
 * (defaults resolved: NV12 scale 0 is the default scale) gets its own INFO, the liveview resuming
 * at a key frame; another request ends the session. */
static void second_hello(const uint8_t *body) {
    uint32_t pixfmt = get32(body + 8) ? get32(body + 8) : SCREENCAST_PIXFMT_H264, scale = get32(body + 12), fps = get32(body + 16);
    int same = get32(body) == SCREENCAST_VERSION && pixfmt == g_pixfmt &&
               (pixfmt == SCREENCAST_PIXFMT_H264 ? !scale && !fps
                : (scale ? scale : DRONE_DEFAULT_SCALE) == (uint32_t)g_scale && (fps ? fps : DRONE_DEFAULT_FPS) == (uint32_t)g_fps);
    if (!same) {
        /* this PC skips a DONE before the INFO with its nonce: it gets one, then the reason */
        send_info(get32(body + 4), g_w, g_h);
        end_session("the PC asked again with other settings: start the cast again");
        return;
    }
    vlog("a new HELO with the same request: answering it");
    if (g_pixfmt == SCREENCAST_PIXFMT_H264) liveview_restart();
    if (send_info(get32(body + 4), g_w, g_h) < 0) end_session("the PC stopped reading");
}

/* PING, QUIT and a later HELO, without waiting. A QUIT followed by a HELO in what has arrived is
 * an earlier session's (its HELO was answered first): the later PC's cast goes on. */
static void handle_pc(void) {
    char tag[4];
    uint8_t body[64];
    size_t len;
    int r, quit = 0;
    while (rx_more(0) > 0) {}
    while ((r = rx_record(tag, body, sizeof body, &len)) == 1) {
        if (!memcmp(tag, "PING", 4) && len >= 8) {
            uint8_t pong[16];
            memcpy(pong, body, 8);
            put64(pong + 8, now_us());
            if (send_record("PONG", pong, sizeof pong, NULL, 0) < 0) end_session("the PC stopped reading");
        } else if (!memcmp(tag, "QUIT", 4)) {
            quit = 1;
        } else if (!memcmp(tag, "HELO", 4) && len == SCREENCAST_HELO_BODY) {
            quit = 0;
            second_hello(body);
        }
    }
    if (quit) end_session("the PC quit");
    if (r < 0) end_session("malformed record from the PC");
    struct pollfd pf = { g_cfd, POLLIN, 0 };
    if (poll(&pf, 1, 0) == 1 && rx_more(0) < 0) end_session("the PC is gone");
}

/* The liveview source: the access units go out as they come, nothing is encoded here. */
static void stream_h264(void) {
    unsigned long sent = 0, dropped = 0;
    uint64_t bytes = 0, delay = 0, report = now_us() + 5000000u;
    uint32_t seq = 0;
    acc_t acc;
    lv_counters_t c;
    liveview_counters(&c);
    acc_reset(&acc, c.t, c.callbacks, c.dropped);
    while (!atomic_load(&g_stop)) {
        handle_pc();
        if (atomic_load(&g_stop)) break;
        liveview_counters(&c);
        if (stat_send(&acc, &c) < 0) { end_session("the PC stopped reading"); break; }
        au_t au;
        int r = liveview_next(&au, 20);
        if (r < 0) { end_session("liveview: the media data service died"); break; }
        if (r == 0) continue;
        uint8_t head[12];
        put64(head, au.pts_us);
        put32(head + 8, seq++);
        uint64_t w0 = now_us();
        int bad = send_record("FRAM", head, sizeof head, au.data, au.n) < 0;
        acc_frame(&acc, au.n, au.key, now_us() - au.pts_us, now_us() - w0);
        delay += now_us() - au.pts_us;
        bytes += au.n;
        sent++;
        free(au.data);
        if (bad) { end_session("the PC stopped reading"); break; }
        if (now_us() >= report) {
            unsigned long d = c.dropped;
            vlog("%lu frames, %.1f Mbit/s in 5 s, %.1f ms from the encoder to the USB write, %lu dropped", sent,
                 (double)bytes * 8 / 5e6, sent ? (double)delay / (double)sent / 1000.0 : 0.0, d - dropped);
            dropped = d;
            sent = 0;
            bytes = delay = 0;
            report = now_us() + 5000000u;
        }
    }
    end_session("stopped");
}

/* The drone source: decoded NV12 frames as they come, thinned and scaled by the source. */
static void stream_nv12(void) {
    unsigned long sent = 0, dropped = 0;
    uint64_t bytes = 0, delay = 0, report = now_us() + 5000000u;
    uint32_t seq = 0;
    acc_t acc;
    lv_counters_t c;
    drone_counters(&c);
    acc_reset(&acc, c.t, c.callbacks, c.dropped);
    while (!atomic_load(&g_stop)) {
        handle_pc();
        if (atomic_load(&g_stop)) break;
        drone_counters(&c);
        if (stat_send(&acc, &c) < 0) { end_session("the PC stopped reading"); break; }
        dframe_t fr;
        int r = 1;
        if (g_first.data) { fr = g_first; g_first.data = NULL; }
        else r = drone_next(&fr, 20);
        if (r < 0) { end_session("drone: the media data service died"); break; }
        if (r == 0) continue;
        if (fr.w != g_w || fr.h != g_h) {
            free(fr.data);
            end_session("drone: the video size changed");
            break;
        }
        uint8_t head[12];
        put64(head, fr.pts_us);
        put32(head + 8, seq++);
        uint64_t w0 = now_us();
        int bad = send_record("FRAM", head, sizeof head, fr.data, fr.n) < 0;
        acc_frame(&acc, fr.n, 1, now_us() - fr.pts_us, now_us() - w0);
        delay += now_us() - fr.pts_us;
        bytes += fr.n;
        sent++;
        free(fr.data);
        if (bad) { end_session("the PC stopped reading"); break; }
        if (now_us() >= report) {
            unsigned long d = c.dropped;
            vlog("%lu frames, %.1f Mbit/s in 5 s, %.1f ms from the callback to the USB write, %lu dropped", sent,
                 (double)bytes * 8 / 5e6, sent ? (double)delay / (double)sent / 1000.0 : 0.0, d - dropped);
            dropped = d;
            sent = 0;
            bytes = delay = 0;
            report = now_us() + 5000000u;
        }
    }
    end_session("stopped");
}

static int valid_scale(uint32_t s) {
    static const int ok[] = TG_LIMIT_SCREENCAP_SCALES;
    for (int i = 0; i < TG_LIMIT_SCREENCAP_SCALES_COUNT; i++) if ((uint32_t)ok[i] == s) return 1;
    return 0;
}

static void session(void) {
    uint8_t h[SCREENCAST_HELO_BODY];
    if (await_hello(h, now_us() + FIRST_CLIENT_S * 1000000ull) < 0) {
        vlog(g_exit ? "stopped" : "no PC within %d s", FIRST_CLIENT_S);
        return;
    }
    uint32_t version = get32(h), nonce = get32(h + 4), pixfmt = get32(h + 8), scale = get32(h + 12), fps = get32(h + 16);
    if (!pixfmt) pixfmt = SCREENCAST_PIXFMT_H264;
    char why[200];
    if (version != SCREENCAST_VERSION) {
        snprintf(why, sizeof why, "the PC speaks protocol %u, this bridge %u: update the mods or the PC side",
                 version, SCREENCAST_VERSION);
    } else if (pixfmt == SCREENCAST_PIXFMT_H264 && (scale || fps)) {
        snprintf(why, sizeof why, "the liveview stream has the size and rate the goggles encode it at: scale and fps must be 0");
    } else if ((pixfmt != SCREENCAST_PIXFMT_H264 && pixfmt != SCREENCAST_PIXFMT_NV12) ||
               (scale && !valid_scale(scale)) || fps > TG_LIMIT_SCREENCAST_FPS_MAX) {
        snprintf(why, sizeof why, "unsupported request: format %u, scale %u, %u fps", pixfmt, scale, fps);
    } else {
        why[0] = 0;
    }
    g_pixfmt = pixfmt;
    const int live = g_pixfmt == SCREENCAST_PIXFMT_H264;
    g_scale = live ? 1 : scale ? (int)scale : DRONE_DEFAULT_SCALE;
    g_fps = live ? TG_LIVEVIEW_FPS_HINT : fps ? (int)fps : DRONE_DEFAULT_FPS;
    g_w = TG_SCREEN_W / g_scale;
    g_h = TG_SCREEN_H / g_scale;
    if (!why[0]) {
        g_live_used = 1;       /* DJI's library may start binder threads even when the open fails */
        if (live) {
            liveview_open(why, sizeof why);
        } else if (drone_open(g_scale, g_fps, why, sizeof why) == 0) {
            /* INFO carries the size of the frame that goes out first, not of one the queue may still replace */
            if (drone_next(&g_first, 0) == 1) { g_w = g_first.w; g_h = g_first.h; }
            else { drone_close(); snprintf(why, sizeof why, "drone: the first frame went away"); }
        }
    }
    if (send_info(nonce, g_w, g_h) < 0) {
        vlog("the PC is not reading");
        /* release the receiver and disconnect now, not at process death: the next bridge may be waiting */
        if (!why[0] && live) liveview_close();
        else if (!why[0]) drone_close();
        free(g_first.data);
        g_first.data = NULL;
        return;
    }
    if (why[0]) {
        vlog("%s", why);
        send_done(why);
        return;
    }
    if (live) vlog("casting the liveview stream, H.264 %dx%d", TG_SCREEN_W, TG_SCREEN_H);
    else vlog("casting the drone's picture, NV12 %dx%d at up to %d fps", g_w, g_h, g_fps);
    if (live) { stream_h264(); liveview_close(); }
    else { stream_nv12(); drone_close(); }
    free(g_first.data);
    g_first.data = NULL;
    vlog("session ended: %s", g_end);
    if (!g_exit) send_done(g_end);
}

/* ---- the interface ------------------------------------------------------------------------ */

static char g_ready[300];

/* 0, or -1 (logged): without the marker no PC says HELO */
static int ready_write(void) {
    snprintf(g_ready, sizeof g_ready, "%s", tmp_path("ready"));
    char tmp[310], b[16];
    snprintf(tmp, sizeof tmp, "%s.tmp", g_ready);
    int n = snprintf(b, sizeof b, "%d\n", (int)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    int ok = fd >= 0 && write(fd, b, (size_t)n) == n;
    if (fd >= 0 && close(fd) < 0) ok = 0;
    if (!ok || rename(tmp, g_ready) < 0) {
        vlog("cannot write %s: %s", g_ready, strerror(errno));
        if (fd >= 0) unlink(tmp);
        g_ready[0] = 0;
        return -1;
    }
    return 0;
}

static void ready_remove(void) {
    if (!g_ready[0]) return;
    char b[16] = "";
    int fd = open(g_ready, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) { (void)!read(fd, b, sizeof b - 1); close(fd); }
    if (atoi(b) == (int)getpid()) unlink(g_ready);
}

/* The video interface for this bridge: an older Screen Cast bridge is asked to exit; anyone
 * else keeps it. Only a verified live Screen Cast bridge is signalled (bulk_signal_holder), so a
 * stale or reused pid never is, and SIGKILL goes only to the holder that got SIGTERM and its
 * grace: one that took the interface meanwhile is asked first. The fd, or -1 (logged). */
static int take_interface(void) {
    for (int i = 0; i < 50 && !bulk_ready() && !g_exit; i++) usleep(100000);
    if (!bulk_ready()) {
        vlog("the USB video interface is not there: the goggles are not in the tinkerglass USB mode");
        return -1;
    }
    uint64_t deadline = 0;
    char asked[96] = "";
    int unverified = 0, unnamed = 0;
    while (!g_exit) {
        char holder[96];
        int fd = bulk_open("screencast", holder, sizeof holder);
        if (fd >= 0) {
            if (asked[0]) vlog("took the USB video interface from the Screen Cast bridge %s, signalled through its pidfd", asked);
            return fd;
        }
        if (errno != EBUSY) { vlog("cannot open the USB video interface: %s", strerror(errno)); return -1; }
        if (asked[0] && strcmp(asked, holder)) asked[0] = 0;
        if (!asked[0]) {
            if (bulk_signal_holder("screencast", holder, SIGTERM)) {
                vlog("asking the running Screen Cast bridge (%s) to exit", holder);
                snprintf(asked, sizeof asked, "%s", holder);
                deadline = now_us() + TAKEOVER_S * 1000000ull;
            } else if (!holder[0] && ++unnamed < 10) {
                /* the holder took the lock and has not written its name yet: up to a second for it */
            } else if (unverified++) {
                vlog("the USB video interface is in use by %s: close it first", holder[0] ? holder : "another program");
                return -1;
            } else {
                continue;              /* the holder may have just exited: the lock once more */
            }
        } else if (now_us() >= deadline) {
            if (now_us() >= deadline + 3000000u) { vlog("the running Screen Cast bridge does not exit"); return -1; }
            bulk_signal_holder("screencast", asked, SIGKILL);
        }
        usleep(100000);
    }
    return -1;
}

int main(int argc, char **argv) {
    if (argc > 1) {
        fprintf(stderr, "usage: %s (the PC chooses the source, size and rate in its HELO)\n", argv[0]);
        return 2;
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;         /* no SA_RESTART: blocking calls return */
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    /* the PC reads it for a refusal's reason (web/cast.ts) */
    snprintf(g_log_path, sizeof g_log_path, "%s", tmp_path(TG_FILE_BRIDGE_LOG));
    char prev[300];
    snprintf(prev, sizeof prev, "%s.1", g_log_path);
    rename(g_log_path, prev);
    g_log = fopen(g_log_path, "we");

    g_cfd = take_interface();
    if (g_cfd < 0) {
        if (g_log) fclose(g_log);
        return 1;
    }
    if (ready_write() < 0) {
        bulk_close();
        if (g_log) fclose(g_log);
        return 1;
    }
    vlog("waiting for a PC (%d s)", FIRST_CLIENT_S);
    session();
    ready_remove();
    if (!g_exit) bulk_drain(SEND_STALL_MS);
    bulk_close();
    if (g_log) fclose(g_log);
    /* DJI's client library keeps binder threads that outlive disconnect and touch its statics:
     * leave without running exit handlers */
    if (g_live_used) _exit(0);
    return 0;
}
