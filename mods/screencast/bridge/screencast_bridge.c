// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * screencast_bridge — goggles side of Screen Cast: the drone's video to a PC over USB or the network.
 *
 *   dji_media_server ── liveview channel (MDC, H.264) ──► liveview.c ──┐
 *   dji_media_server ── wireless-decoder channel (MDC, NV12) ─► drone.c ┤
 *   dji_media_server ── composited picture (MDC, NV12) ─► hevc_enc.c ───┴─► send
 *                                                                          │
 *                                          USB video interface, or TCP over the network mod's link
 *
 * Started by a launch request (tg screencast, the web panel, both through the control link)
 * or from the More menu. Arguments: "usb" serves over the USB video interface and ignores the
 * config (and "toggle"); "toggle" stops a running bridge, or starts one when none runs; "stop"
 * stops a running bridge and takes the network mod's link down; none: the network mod's link
 * when it is up or its mode is not off, else USB. A bridge holds $TG_RUN_DIR/bridge.lock for
 * its lifetime; one that starts asks the holder to exit first. USB: it takes the video
 * interface (device/lib/usbvideo: one program at a time; PC Display is not asked to exit),
 * writes its pid to $TG_RUN_DIR/ready, serves one PC and exits: when that PC leaves, or when
 * none says HELO within FIRST_CLIENT_S. Network: the network mod brings its link up
 * (net_ask.c), the bridge listens on TCP on the link's address and answers UDP discovery on its
 * interface (net.c), writes ready, and serves each connection in a process of its own, one
 * stream at a time, until stopped or NET_IDLE_S without a streaming viewer or a discovery
 * request; what happens to a link it brought up follows leave_up, and it takes down only that
 * link, not a later one. The source runs only while a viewer is there. The bridge leaves the
 * display alone; it writes only its run dir and, for the HTTPS viewer, its certificate
 * authority in its data dir (tls_cert.h). Wire format: bridge.h; the browser viewer (a second
 * TCP port, and the same over TLS on a third): http.h, tls.h.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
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
#include <net/if.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "bridge.h"
#include "cast_config.h"
#include "http.h"
#include "net.h"
#include "net_ask.h"
#include "status.h"
#include "tg_contract.h"
#include "tg_status.h"
#include "tls.h"

#define FIRST_CLIENT_S TG_LIMIT_SCREENCAST_FIRST_CLIENT_S      /* a PC says HELO within this, else the interface goes back */
#define TAKEOVER_S TG_LIMIT_SCREENCAST_TAKEOVER_S              /* an older Screen Cast bridge has this long to exit */
#define SEND_STALL_MS TG_LIMIT_SCREENCAST_SEND_STALL_MS        /* the PC stopped reading: the session ends */
#define DRONE_DEFAULT_SCALE 2
#define DRONE_DEFAULT_FPS 30
#define NET_HELO_S 5
#define NET_IDLE_S 1800
#define EXIT_WAIT_S 8                  /* covers a bridge stopped while the network program undoes a start (6 s) */
#define KIDS_STOP_MS 2000
#define MAX_KIDS 4
#define SIGNAL_EVERY_US 2000000ull
#define REEXEC_ENV "TG_SCREENCAST_REEXEC"   /* "<re-executions so far> <1: this bridge brought the link up> <its holder>" */
#define RC_REEXEC 3

#ifndef TG_BUILD_VERSION
#define TG_BUILD_VERSION "dev"
#endif

static FILE *g_log;
static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;
static volatile sig_atomic_t g_exit;
static atomic_int g_stop;              /* the session ends */
static char g_end[160];                /* why (first reason wins) */
static int g_cfd = -1;                 /* the PC's byte stream */
static int g_live_used;                /* DJI's client library ran in this process */
static int g_net;
static int g_helo_s = FIRST_CLIENT_S;
static tls_server_t g_tls_server;      /* the HTTPS viewer's CA and certificate, once tls_start made them */
static int g_tls_up;
static int g_tls_port;
static status_shared_t g_sh_local;
static status_shared_t *g_sh = &g_sh_local;     /* a page shared with the session processes (status.h) */
static uint64_t g_start_us;
static pid_t g_sampler;
static tls_conn_t *g_tls;              /* this browser connection's TLS, in its session process */
static char **g_argv;
static int g_reexecs;                  /* times this bridge was started again for a fresh encoder state */
static int g_reexec_link;              /* the bridge before the re-execution brought the link up */
static char g_reexec_holder[48];       /* that link's holder (net_link_t.holder), "-" when unknown */
static int g_lock = -1;                /* bridge.lock, held (flock) for the bridge's lifetime */
static atomic_int *g_kid_cast;         /* network: per session slot, shared with the session processes */
static int g_slot = -1;                /* this session process's slot */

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
    if (g_log) { fprintf(g_log, "%llu %s\n", (unsigned long long)(now_us() / 1000), buf); fflush(g_log); }
    pthread_mutex_unlock(&g_log_mu);
}

static void on_signal(int sig) { (void)sig; g_exit = 1; atomic_store(&g_stop, 1); }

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

/* one record: tag, a fixed head, then data */
static int send_record(const char tag[4], const uint8_t *head, size_t head_n, const uint8_t *data, size_t data_n) {
    uint8_t pre[8];
    put32(pre, (uint32_t)(4 + head_n + data_n));
    memcpy(pre + 4, tag, 4);
    return write_all(pre, sizeof pre) < 0 || (head_n && write_all(head, head_n) < 0) || (data_n && write_all(data, data_n) < 0) ? -1 : 0;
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
static int g_enc;                      /* our HEVC encoder's source for this session (SRC_*; SRC_LIVEVIEW: DJI's H.264 stream) */
static int g_enc_mbit;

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

/* once a second; in and dropped are the source's running totals */
static int stat_send(acc_t *a, uint64_t in, uint64_t dropped, uint32_t queue) {
    uint64_t t = now_us();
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

/* PING and QUIT, without waiting */
static void handle_pc(void) {
    char tag[4];
    uint8_t body[64];
    size_t len;
    int r;
    while (rx_more(0) > 0) {}
    while ((r = rx_record(tag, body, sizeof body, &len)) == 1) {
        if (!memcmp(tag, "PING", 4) && len >= 8) {
            uint8_t pong[16];
            memcpy(pong, body, 8);
            put64(pong + 8, now_us());
            if (send_record("PONG", pong, sizeof pong, NULL, 0) < 0) end_session("the PC stopped reading");
        } else if (!memcmp(tag, "QUIT", 4)) {
            end_session("the PC quit");
        }
    }
    if (r < 0) end_session("malformed record from the PC");
    struct pollfd pf = { g_cfd, POLLIN, 0 };
    if (poll(&pf, 1, 0) == 1 && rx_more(0) < 0) end_session("the PC is gone");
}

/* our encoder's settings in effect: the mod's, with what POST /control changed since the bridge started */
static enc_want_t enc_wanted(const cast_cfg_t *cfg) {
    enc_want_t base = { cfg->enc_fps, cfg->enc_mbit };
    enc_want_t ov = { atomic_load(&g_sh->ctl_fps), atomic_load(&g_sh->ctl_mbit) };
    return control_effective(&base, &ov);
}

/* A POST /control since the stream opened (*gen) is applied to our encoder now. */
static void follow_control(int *gen) {
    int g = atomic_load(&g_sh->ctl_gen);
    if (g == *gen) return;
    *gen = g;
    if (!g_enc) return;
    cast_cfg_t cfg;
    cast_config(&cfg);
    enc_want_t w = enc_wanted(&cfg);
    vlog("control: %d fps, %d Mbit/s asked", w.fps, w.mbit);
    enc_reconfigure(&w);
}

typedef struct {
    uint64_t at;
    unsigned long bytes, frames, write_ms_max, callbacks;
} stream_window_t;

static void stream_publish(stream_window_t *w, unsigned long skipped, int enc) {
    uint64_t t = now_us();
    if (t - w->at < 1000000) return;
    lv_counters_t c;
    if (enc) enc_counters(&c); else liveview_counters(&c);
    unsigned long us = (unsigned long)(t - w->at);
    atomic_store(&g_sh->kbit_s, (unsigned)(w->bytes * 8000000ul / us / 1000));
    atomic_store(&g_sh->fps, (int)((w->frames * 1000000ul + us / 2) / us));
    atomic_store(&g_sh->write_ms_max, (unsigned)w->write_ms_max);
    atomic_store(&g_sh->drops, (unsigned)c.dropped);
    atomic_store(&g_sh->stale_drops, (unsigned)skipped);
    atomic_store(&g_sh->activity_us, t);
    atomic_store(&g_sh->source_fps, (int)(((c.callbacks - w->callbacks) * 1000000ul + us / 2) / us));
    if (enc) {
        int ew, eh;
        enc_size(&ew, &eh);
        atomic_store(&g_sh->width, ew);
        atomic_store(&g_sh->height, eh);
        atomic_store(&g_sh->target_kbit_s, (unsigned)enc_kbps());
    }
    w->at = t;
    w->callbacks = c.callbacks;
    w->bytes = w->frames = w->write_ms_max = 0;
}

static void stream_announce(int enc) {
    atomic_store(&g_sh->source, enc);
    atomic_store(&g_sh->width, enc ? g_w : 0);
    atomic_store(&g_sh->height, enc ? g_h : 0);
    atomic_store(&g_sh->fps, 0);
    atomic_store(&g_sh->kbit_s, 0);
    atomic_store(&g_sh->target_kbit_s, enc ? (unsigned)g_enc_mbit * 1000u : 0);
    atomic_store(&g_sh->drops, 0);
    atomic_store(&g_sh->stale_drops, 0);
    atomic_store(&g_sh->write_ms_max, 0);
    atomic_store(&g_sh->activity_us, now_us());
    atomic_store(&g_sh->source_fps, 0);
    atomic_store(&g_sh->streaming_pid, (int)getpid());
}

/* The video sources: the access units (DJI's H.264, or our HEVC) go out as they come. */
static void stream_au(void) {
    unsigned long sent = 0, dropped = 0;
    uint64_t bytes = 0, delay = 0, report = now_us() + 5000000u;
    uint32_t seq = 0;
    acc_t acc;
    lv_counters_t c;
    if (g_enc) enc_counters(&c); else liveview_counters(&c);
    acc_reset(&acc, now_us(), c.callbacks, c.dropped);
    stream_window_t win = { now_us(), 0, 0, 0, c.callbacks };
    int gen = atomic_load(&g_sh->ctl_gen);
    stream_announce(g_enc);
    while (!atomic_load(&g_stop)) {
        handle_pc();
        follow_control(&gen);
        stream_publish(&win, 0, g_enc);
        if (g_enc) enc_counters(&c); else liveview_counters(&c);
        if (stat_send(&acc, c.callbacks, c.dropped, c.queue) < 0) { end_session("the PC stopped reading"); break; }
        au_t au;
        int r = g_enc ? enc_next(&au, 20) : liveview_next(&au, 20);
        if (r < 0) { end_session(g_enc ? "hevc: the encoder or the media data service stopped" : "liveview: the media data service died"); break; }
        if (r == 0) continue;
        uint8_t head[12], stmp[SCREENCAST_STMP_BODY];
        put64(head, au.pts_us);
        put32(head + 8, seq);
        uint64_t w0 = now_us();
        put32(stmp, seq++);
        put64(stmp + 4, au.pts_us);
        put64(stmp + 12, au.done_us ? au.done_us : au.pts_us);
        put64(stmp + 20, w0);
        int bad = send_record("STMP", stmp, sizeof stmp, NULL, 0) < 0 || send_record("FRAM", head, sizeof head, au.data, au.n) < 0;
        acc_frame(&acc, au.n, au.key, now_us() - au.pts_us, now_us() - w0);
        unsigned long wms = (unsigned long)((now_us() - w0) / 1000);
        if (wms > win.write_ms_max) win.write_ms_max = wms;
        win.bytes += au.n;
        win.frames++;
        delay += now_us() - au.pts_us;
        bytes += au.n;
        sent++;
        free(au.data);
        if (bad) { end_session("the PC stopped reading"); break; }
        if (now_us() >= report) {
            unsigned long d = c.dropped;
            vlog("%lu frames, %.1f Mbit/s in 5 s, %.1f ms from the encoder to the write, %lu dropped", sent,
                 (double)bytes * 8 / 5e6, sent ? (double)delay / (double)sent / 1000.0 : 0.0, d - dropped);
            dropped = d;
            sent = 0;
            bytes = delay = 0;
            report = now_us() + 5000000u;
        }
    }
    atomic_store(&g_sh->streaming_pid, 0);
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
    acc_reset(&acc, now_us(), c.callbacks, c.dropped);
    while (!atomic_load(&g_stop)) {
        handle_pc();
        drone_counters(&c);
        if (stat_send(&acc, c.callbacks, c.dropped, c.queue) < 0) { end_session("the PC stopped reading"); break; }
        dframe_t fr;
        int r = drone_next(&fr, 20);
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
            vlog("%lu frames, %.1f Mbit/s in 5 s, %.1f ms from the callback to the write, %lu dropped", sent,
                 (double)bytes * 8 / 5e6, sent ? (double)delay / (double)sent / 1000.0 : 0.0, d - dropped);
            dropped = d;
            sent = 0;
            bytes = delay = 0;
            report = now_us() + 5000000u;
        }
    }
    end_session("stopped");
}

/* ---- session ------------------------------------------------------------------------------ */

static int valid_scale(uint32_t s) {
    static const int ok[] = TG_LIMIT_SCREENCAP_SCALES;
    for (int i = 0; i < TG_LIMIT_SCREENCAP_SCALES_COUNT; i++) if ((uint32_t)ok[i] == s) return 1;
    return 0;
}

/* One stream at a time, whoever asks (a PC's session or a browser's): the lock is held until the process exits. */
static int stream_lock(void) {
    int fd = open(tmp_path("stream.lock"), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) {
        vlog("cannot open the stream lock: %s", strerror(errno));
        return 1;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) == 0) return 1;
    close(fd);
    return 0;
}

/* source (SRC_*; -1: the setting), or DJI's liveview when the hardware encoder cannot start: 0, or -1 with the
 * reason in why. Sets g_enc, g_enc_mbit, g_pixfmt, g_w, g_h and g_fps. */
static int open_video(char *why, size_t n, int source) {
    cast_cfg_t cfg;
    cast_config(&cfg);
    if (source < 0) source = cfg.source;
    enc_want_t want = enc_wanted(&cfg);
    g_enc = SRC_LIVEVIEW;
    g_enc_mbit = want.mbit;
    g_pixfmt = SCREENCAST_PIXFMT_H264;
    if (status_source_for(g_sh, source) != source) {
        vlog("hevc: off after a failure; forwarding DJI's liveview");
    } else if (source != SRC_LIVEVIEW) {
        int r = enc_open(&want, why, n);
        if (r == 0) {
            status_enc_opened(g_sh, (int)getpid());
            g_enc = source;
            g_pixfmt = SCREENCAST_PIXFMT_HEVC;
            enc_size(&g_w, &g_h);
            g_fps = enc_fps();
            return 0;
        }
        if (r != ENC_UNAVAILABLE) return -1;
        vlog("%s; forwarding DJI's liveview stream instead", why);
    }
    g_fps = TG_LIVEVIEW_FPS_HINT;
    why[0] = 0;
    return liveview_open(why, n);
}

static void close_video(int enc) {
    if (!enc) {
        liveview_close();
        return;
    }
    int bad = enc_verdict() > ENC_JUDGE_OK;
    enc_close();
    status_enc_closed(g_sh, (int)getpid());
    if (bad) status_enc_slow(g_sh);
}

static void session(const char *refuse) {
    uint8_t h[SCREENCAST_HELO_BODY];
    if (await_hello(h, now_us() + g_helo_s * 1000000ull) < 0) {
        vlog(g_exit ? "stopped" : "no PC within %d s", g_helo_s);
        return;
    }
    uint32_t version = get32(h), nonce = get32(h + 4), pixfmt = get32(h + 8), scale = get32(h + 12), fps = get32(h + 16);
    char why[200];
    if (version != SCREENCAST_VERSION) {
        snprintf(why, sizeof why, "the PC speaks protocol %u, this bridge %u: update the mods or the PC side",
                 version, SCREENCAST_VERSION);
    } else if (refuse) {
        snprintf(why, sizeof why, "%s", refuse);
    } else if ((pixfmt == SCREENCAST_PIXFMT_H264 || pixfmt == SCREENCAST_PIXFMT_HEVC) && (scale || fps)) {
        snprintf(why, sizeof why, "the video stream has the size and rate the goggles encode it at: scale and fps must be 0");
    } else if ((pixfmt && pixfmt != SCREENCAST_PIXFMT_H264 && pixfmt != SCREENCAST_PIXFMT_HEVC && pixfmt != SCREENCAST_PIXFMT_NV12) ||
               (scale && !valid_scale(scale)) || fps > TG_LIMIT_SCREENCAST_FPS_MAX) {
        snprintf(why, sizeof why, "unsupported request: format %u, scale %u, %u fps", pixfmt, scale, fps);
    } else if (g_net && pixfmt == SCREENCAST_PIXFMT_NV12 && (scale ? scale : DRONE_DEFAULT_SCALE) != 4) {
        snprintf(why, sizeof why, "NV12 over the network needs --scale=4");
    } else if (!stream_lock()) {
        snprintf(why, sizeof why, "another PC is already casting: one at a time");
    } else {
        why[0] = 0;
    }
    const int live = pixfmt != SCREENCAST_PIXFMT_NV12;
    g_pixfmt = live ? SCREENCAST_PIXFMT_H264 : SCREENCAST_PIXFMT_NV12;
    g_enc = SRC_LIVEVIEW;
    g_scale = live ? 1 : scale ? (int)scale : DRONE_DEFAULT_SCALE;
    g_fps = live ? TG_LIVEVIEW_FPS_HINT : fps ? (int)fps : DRONE_DEFAULT_FPS;
    g_w = TG_SCREEN_W / g_scale;
    g_h = TG_SCREEN_H / g_scale;
    if (!why[0]) {
        g_live_used = 1;       /* DJI's library may start binder threads even when the open fails */
        if (live) open_video(why, sizeof why, pixfmt == SCREENCAST_PIXFMT_HEVC ? -1 : SRC_LIVEVIEW);
        else if (drone_open(g_scale, g_fps, why, sizeof why) == 0) drone_peek_size(&g_w, &g_h);
    }
    if (send_info(nonce, g_w, g_h) < 0) {
        vlog("the PC is not reading");
        /* release the receiver and disconnect now, not at process death: the next bridge may be waiting */
        if (!why[0] && live) liveview_close();
        else if (!why[0]) drone_close();
        return;
    }
    if (why[0]) {
        vlog("%s", why);
        send_done(why);
        return;
    }
    if (g_kid_cast && g_slot >= 0) atomic_store(&g_kid_cast[g_slot], 1);
    if (live) vlog("casting %s, %s %dx%d", g_enc ? "our encoded picture" : "the liveview stream", g_pixfmt == SCREENCAST_PIXFMT_HEVC ? "HEVC" : "H.264", g_w, g_h);
    else vlog("casting the drone's picture, NV12 %dx%d at up to %d fps", g_w, g_h, g_fps);
    if (live) { stream_au(); close_video(g_enc); }
    else { stream_nv12(); drone_close(); }
    vlog("session ended: %s", g_end);
    if (!g_exit) send_done(g_end);
}

/* ---- the browser ---------------------------------------------------------------------------- */

#define TLS_HANDSHAKE_MS 5000
#define TLS_CLOSE_MS 500

static int web_write(const void *data, size_t n) {
    return g_tls ? tls_send(g_tls, data, n, SEND_STALL_MS) : write_all(data, n);
}

static int web_flush(void) {
    return g_tls ? tls_flush(g_tls, SEND_STALL_MS) : 0;
}

/* Some bytes from the browser: how many, or <= 0 at the deadline, on exit and when the browser is gone. */
static ssize_t web_read(void *buf, size_t cap, uint64_t deadline) {
    uint64_t t = now_us();
    if (t >= deadline || g_exit) return -1;
    int ms = (int)((deadline - t) / 1000) + 1;
    if (g_tls) return tls_recv(g_tls, buf, cap, ms);
    struct pollfd pf = { g_cfd, POLLIN, 0 };
    if (poll(&pf, 1, ms) <= 0) return -1;
    return recv(g_cfd, buf, cap, 0);
}

static int web_gone(void) {
    char in[256];
    if (!g_tls) {
        ssize_t got = recv(g_cfd, in, sizeof in, MSG_DONTWAIT);
        return got == 0 || (got < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR);
    }
    struct pollfd pf = { g_cfd, POLLIN, 0 };
    return poll(&pf, 1, 0) > 0 && tls_recv(g_tls, in, sizeof in, TLS_CLOSE_MS) <= 0;
}

static int http_send(int code, const char *type, const char *extra, const char *body, size_t n) {
    char head[384];
    size_t hn = http_head(head, sizeof head, code, type, (long)n, extra);
    return hn && web_write(head, hn) == 0 && (!n || web_write(body, n) == 0) && web_flush() == 0 ? 0 : -1;
}

static void http_text(int code, const char *text) {
    http_send(code, "text/plain; charset=utf-8", NULL, text, strlen(text));
}

static void http_tls_info(void) {
    char body[128];
    if (g_tls_up) {
        char fp[TLS_FINGERPRINT_HEX];
        tls_ca_fingerprint(&g_tls_server.ca, fp);
        snprintf(body, sizeof body, "{\"https\":%d,\"ca\":\"%s\"}", g_tls_port, fp);
    } else {
        snprintf(body, sizeof body, "{\"https\":0}");
    }
    http_send(200, "application/json", NULL, body, strlen(body));
}

static void http_ca(http_route_t route) {
    if (!g_tls_up) {
        http_text(404, "HTTPS is off");
    } else if (route == HTTP_CA_CERT) {
        http_send(200, "application/x-x509-ca-cert", "Content-Disposition: attachment; filename=\"tinkerglass-ca.crt\"\r\n",
                  (const char *)g_tls_server.ca.cert, g_tls_server.ca.cert_n);
    } else {
        char profile[4096];
        size_t n = tls_ca_profile(&g_tls_server.ca, profile, sizeof profile);
        if (n) http_send(200, "application/x-apple-aspen-config", "Content-Disposition: attachment; filename=\"tinkerglass-ca.mobileconfig\"\r\n", profile, n);
        else http_text(503, "cannot make the profile");
    }
}

/* GET /stream: the liveview's access units as they come (http.h); nothing is encoded here. */
static void stream_http(const char *req, size_t reqn) {
    char why[200], id[24];
    int want = -1;
    int q = http_query(req, reqn, "source", id, sizeof id);
    if (q < 0 || (q > 0 && (want = status_source_index(id)) < 0)) {
        http_text(400, "unknown source");
        return;
    }
    if (!stream_lock()) {
        http_text(503, "another PC is already casting: one at a time");
        return;
    }
    g_live_used = 1;
    net_set_sndbuf(g_cfd, HTTP_SNDBUF_BYTES);
    if (open_video(why, sizeof why, want) < 0) {
        vlog("browser: %s", why);
        http_text(503, why);
        return;
    }
    char head[256];
    size_t hn = http_head(head, sizeof head, 200, "application/octet-stream", -1, NULL);
    int bad = !hn || web_write(head, hn) < 0 || web_flush() < 0;
    unsigned long sent = 0, skipped = 0;
    int resync = 0;
    const int enc = g_enc, hevc = g_pixfmt == SCREENCAST_PIXFMT_HEVC;
    lv_counters_t c0;
    if (enc) enc_counters(&c0); else liveview_counters(&c0);
    stream_window_t win = { now_us(), 0, 0, 0, c0.callbacks };
    int gen = atomic_load(&g_sh->ctl_gen);
    stream_announce(enc);
    if (!bad) vlog("browser: casting %s, %s", enc ? "our encoded picture" : "the liveview stream", hevc ? "HEVC" : "H.264");
    if (!bad && g_kid_cast && g_slot >= 0) atomic_store(&g_kid_cast[g_slot], 1);
    while (!bad && !atomic_load(&g_stop)) {
        if (web_gone()) break;
        follow_control(&gen);
        stream_publish(&win, skipped, enc);
        au_t au;
        int r = enc ? enc_next(&au, 50) : liveview_next(&au, 50);
        if (r < 0) { vlog("browser: %s", enc ? "hevc: the encoder or the media data service stopped" : "liveview: the media data service died"); break; }
        if (r == 0) continue;
        if (!http_admit(&resync, au.key, now_us() - au.pts_us)) {
            free(au.data);
            skipped++;
            if (enc) enc_request_key();
            continue;
        }
        uint8_t unit[HTTP_AU_HEAD];
        http_au_head(unit, au.n, au.key, hevc, (uint32_t)(au.pts_us / 1000));
        uint64_t t0 = now_us();
        bad = web_write(unit, sizeof unit) < 0 || web_write(au.data, au.n) < 0 || web_flush() < 0;
        unsigned long ms = (unsigned long)((now_us() - t0) / 1000);
        if (ms > win.write_ms_max) win.write_ms_max = ms;
        win.bytes += au.n + HTTP_AU_HEAD;
        win.frames++;
        free(au.data);
        sent++;
    }
    atomic_store(&g_sh->streaming_pid, 0);
    close_video(enc);
    vlog("browser: ended after %lu frames, %lu stale ones dropped", sent, skipped);
}

static int stream_busy(void) {
    int fd = open(tmp_path("stream.lock"), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) return 0;
    int busy = flock(fd, LOCK_EX | LOCK_NB) != 0;
    close(fd);
    return busy;
}

static void http_status(void) {
    uint64_t now = now_us();
    struct sockaddr_in peer;
    socklen_t pl = sizeof peer;
    if (getpeername(g_cfd, (struct sockaddr *)&peer, &pl) == 0 && peer.sin_family == AF_INET)
        inet_ntop(AF_INET, &peer.sin_addr, g_sh->peer, sizeof g_sh->peer);
    atomic_store(&g_sh->status_us, now);
    int pid = atomic_load(&g_sh->streaming_pid);
    cast_cfg_t cfg;
    cast_config(&cfg);
    status_view_t v = {
        .version = TG_BUILD_VERSION,
        .uptime_s = (unsigned)((now - g_start_us) / 1000000ull),
        .busy = stream_busy(),
        .clients = pid > 0 && kill((pid_t)pid, 0) == 0,
        .https_port = g_tls_up ? g_tls_port : 0,
        .idle_source = cfg.source,
        .idle_target_kbit_s = enc_wanted(&cfg).mbit * 1000,
        .enc_fps = enc_wanted(&cfg).fps,
        .enc_mbit = enc_wanted(&cfg).mbit,
        .control = 1,
        .now_us = now,
    };
    char body[2048];
    size_t n = status_json(body, sizeof body, g_sh, &v);
    if (n) http_send(200, "application/json", NULL, body, n);
    else http_text(503, "status too large");
}

/* POST /control (control.h): new encoder settings for this bridge's life, or the stop */
static void http_control(const char *req, size_t n) {
    control_t c;
    char why[160], body[160];
    if (control_parse(req, n, &c, why, sizeof why) < 0) {
        http_text(400, why);
        return;
    }
    if (c.stop) {
        char who[INET_ADDRSTRLEN] = "?";
        struct sockaddr_in peer;
        socklen_t pl = sizeof peer;
        if (getpeername(g_cfd, (struct sockaddr *)&peer, &pl) == 0 && peer.sin_family == AF_INET) inet_ntop(AF_INET, &peer.sin_addr, who, sizeof who);
        vlog("control: stop%s, asked by %s", c.link_down ? " and the link down" : "", who);
        if (c.link_down) atomic_store(&g_sh->stop_link, 1);
        snprintf(body, sizeof body, "{\"stopping\":true,\"network_down\":%s}", c.link_down ? "true" : "false");
        http_send(200, "application/json", NULL, body, strlen(body));
        kill(getppid(), SIGTERM);
        return;
    }
    if (c.want.fps >= 0) atomic_store(&g_sh->ctl_fps, c.want.fps);
    if (c.want.mbit >= 0) atomic_store(&g_sh->ctl_mbit, c.want.mbit);
    atomic_fetch_add(&g_sh->ctl_gen, 1);
    cast_cfg_t cfg;
    cast_config(&cfg);
    enc_want_t w = enc_wanted(&cfg);
    snprintf(body, sizeof body, "{\"enc_fps\":%d,\"enc_mbit\":%d}", w.fps, w.mbit);
    http_send(200, "application/json", NULL, body, strlen(body));
}

static void http_session(void) {
    char req[HTTP_REQUEST_MAX];
    size_t n = 0;
    http_route_t route = HTTP_BAD;
    uint64_t deadline = now_us() + 5000000ull;
    for (;;) {
        int r = http_request(req, n, &route);
        if (r < 0) { http_text(400, "request too large"); return; }
        if (r > 0) break;
        ssize_t got = web_read(req + n, sizeof req - n, deadline);
        if (got <= 0) return;
        n += (size_t)got;
    }
    switch (route) {
    case HTTP_PAGE:
        atomic_store(&g_sh->activity_us, now_us());
        http_send(200, "text/html; charset=utf-8", NULL, viewer_html, viewer_html_len);
        break;
    case HTTP_STREAM: stream_http(req, n); break;
    case HTTP_STATUS: http_status(); break;
    case HTTP_CONTROL: http_control(req, n); break;
    case HTTP_PING: {
        char body[48];
        snprintf(body, sizeof body, "{\"us\":%llu}", (unsigned long long)now_us());
        http_send(200, "application/json", NULL, body, strlen(body));
        break;
    }
    case HTTP_TLS_INFO: http_tls_info(); break;
    case HTTP_CA_PAGE: http_send(200, "text/html; charset=utf-8", NULL, trust_html, trust_html_len); break;
    case HTTP_CA_CERT:
    case HTTP_CA_PROFILE: http_ca(route); break;
    case HTTP_NOT_FOUND: http_text(404, "not found"); break;
    case HTTP_METHOD: http_text(405, "GET only (POST for /control)"); break;
    default: http_text(400, "bad request"); break;
    }
}

/* ---- the interface ------------------------------------------------------------------------ */

/* run-dir files holding a bridge's pid: "ready" while it serves (core.link waits for it), "bridge.pid" from
 * its start (a newer bridge finds it there, also while Wi-Fi is still coming up) */
static char g_ready[300], g_pidfile[300];

static pid_t read_pid(const char *path) {
    char b[16] = "";
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    (void)!read(fd, b, sizeof b - 1);
    close(fd);
    return (pid_t)atoi(b);
}

static void pid_write(char *path, size_t n, const char *name) {
    snprintf(path, n, "%s", tmp_path(name));
    char tmp[310], b[16];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    int len = snprintf(b, sizeof b, "%d\n", (int)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    int ok = fd >= 0 && write(fd, b, (size_t)len) == len;
    if (fd >= 0 && close(fd) < 0) ok = 0;
    if (!ok || rename(tmp, path) < 0) {
        vlog("cannot write %s: %s", path, strerror(errno));
        unlink(tmp);
        path[0] = 0;
    }
}

static void pid_remove(const char *path) {
    if (path[0] && read_pid(path) == getpid()) unlink(path);
}

static void ready_write(void) { pid_write(g_ready, sizeof g_ready, "ready"); }

static void ready_remove(void) { pid_remove(g_ready); }

/* The video interface for this bridge: an older Screen Cast bridge is asked to exit; anyone
 * else keeps it. Only a verified live Screen Cast bridge is signalled (bulk_signal_holder), so a
 * stale or reused pid never is. The fd, or -1 (logged). */
static int take_interface(void) {
    for (int i = 0; i < 50 && !bulk_ready() && !g_exit; i++) usleep(100000);
    if (!bulk_ready()) {
        vlog("the USB video interface is not there: the goggles are not in the tinkerglass USB mode");
        return -1;
    }
    uint64_t deadline = now_us() + TAKEOVER_S * 1000000ull;
    int asked = 0, unverified = 0;
    while (!g_exit) {
        char holder[96];
        int fd = bulk_open("screencast", holder, sizeof holder);
        if (fd >= 0) return fd;
        if (errno != EBUSY) { vlog("cannot open the USB video interface: %s", strerror(errno)); return -1; }
        int late = now_us() >= deadline;
        if (late && now_us() >= deadline + 3000000u) { vlog("the running Screen Cast bridge does not exit"); return -1; }
        if (!asked || late) {
            if (bulk_signal_holder("screencast", late ? SIGKILL : SIGTERM)) {
                if (!asked) vlog("asking the running Screen Cast bridge (%s) to exit", holder);
                asked = 1;
            } else if (unverified++) {
                vlog("the USB video interface is in use by %s: close it first", holder[0] ? holder : "another program");
                return -1;
            } else {
                continue;              /* the holder may have just exited: the lock once more */
            }
        }
        usleep(100000);
    }
    return -1;
}

static int bridge_alive(pid_t pid) {
    char path[48], buf[256];
    snprintf(path, sizeof path, "/proc/%d/comm", (int)pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n < 15 || memcmp(buf, "screencast_brid", 15)) return 0;
    snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = 0;
    const char *p = strrchr(buf, ')');
    return p && p[1] == ' ' && p[2] != 'Z' && p[2] != 'X';
}

/* A running bridge is asked to exit: 0 none, 1 it did, -1 it does not. */
static int take_over(void) {
    pid_t pid = read_pid(tmp_path("bridge.pid"));
    if (pid <= 1 || pid == getpid() || !bridge_alive(pid)) pid = read_pid(tmp_path("ready"));
    if (pid <= 1 || pid == getpid() || !bridge_alive(pid)) return 0;
    kill(pid, SIGTERM);
    uint64_t deadline = now_us() + EXIT_WAIT_S * 1000000ull;
    while (bridge_alive(pid) && now_us() < deadline && !g_exit) usleep(50000);
    return bridge_alive(pid) ? -1 : 1;
}

static int serve_usb(void) {
    g_cfd = take_interface();
    if (g_cfd < 0) return 1;
    ready_write();
    vlog("waiting for a PC (%d s)", FIRST_CLIENT_S);
    session(NULL);
    ready_remove();
    if (!g_exit) bulk_drain(SEND_STALL_MS);
    bulk_close();
    return 0;
}

/* ---- the network: one session process per connection ------------------------------------- */

static pid_t g_kid[MAX_KIDS];
static int g_kid_busy[MAX_KIDS];       /* not serving a PC: refused, or a browser (it holds stream.lock instead) */
static char g_kid_addr[MAX_KIDS][INET_ADDRSTRLEN];

/* Home, the LIVE footer and the pill (mod.json home, tg_status.h); lan: serving the network, not USB */
static void cast_status(int lan, int viewers, int fps, unsigned kbit) {
    char text[TG_HOME_STATUS_MAX], value[32], detail[64] = "";
    if (!lan) snprintf(value, sizeof value, "On");
    else if (viewers > 0) snprintf(value, sizeof value, "%d watching", viewers);
    else snprintf(value, sizeof value, "On, no viewers");
    if (fps > 0) snprintf(detail, sizeof detail, "%s%d fps  ·  %.1f Mbit/s", viewers > 0 ? "" : "waiting  ·  ", fps, kbit / 1000.0);
    else if (lan && !viewers) snprintf(detail, sizeof detail, "Waiting for a viewer");
    const char *tone = viewers > 0 ? "green" : "blue";
    int n = snprintf(text, sizeof text, "pid=%d\ntone=%s\nvalue=%s\ndetail=%s\nshort=%s\ntag=%s\nglyph=cast\nlevel=%d\npill=cast %s %d\n",
                     (int)getpid(), tone, value, detail, viewers > 0 ? value : "On", lan ? "LAN" : "USB", viewers > 0, tone,
                     viewers);
    for (int i = 0; lan && i < MAX_KIDS && n > 0 && (size_t)n < sizeof text; i++)
        if (g_kid[i] && *g_kid_addr[i] && (!g_kid_cast || atomic_load(&g_kid_cast[i])))
            n += snprintf(text + n, sizeof text - (size_t)n, "viewer=%s\t%d fps\n", g_kid_addr[i], fps);
    if (n > 0 && (size_t)n < sizeof text) tg_status_store(tmp_path(TG_HOME_STATUS), text);
}

static void on_child(int sig) { (void)sig; }

static int kids_alive(int serving_only) {
    int n = 0;
    for (int i = 0; i < MAX_KIDS; i++) n += g_kid[i] && !(serving_only && g_kid_busy[i]);
    return n;
}

static int kids_casting(void) {
    int n = 0;
    for (int i = 0; i < MAX_KIDS; i++) n += g_kid[i] && (!g_kid_cast || atomic_load(&g_kid_cast[i]));
    return n;
}

static void reap_kids(void) {
    for (int i = 0; i < MAX_KIDS; i++) {
        if (!g_kid[i]) continue;
        int st;
        pid_t r = waitpid(g_kid[i], &st, WNOHANG);
        if (r == 0) continue;
        if (r > 0 && (!g_kid_busy[i] || !WIFEXITED(st)))
            vlog("session process %d %s %d", (int)r, WIFEXITED(st) ? "exited with" : "died of signal",
                 WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st));
        if (r > 0 && status_enc_reaped(g_sh, (int)r))
            vlog("session process %d died with the encoder open: liveview from now on", (int)r);
        g_kid[i] = 0;
    }
}

static void stop_kids(void) {
    for (int i = 0; i < MAX_KIDS; i++) if (g_kid[i]) kill(g_kid[i], SIGTERM);
    for (int t = 0; t < KIDS_STOP_MS / 20 && kids_alive(0); t++) {
        reap_kids();
        if (kids_alive(0)) usleep(20000);
    }
    for (int i = 0; i < MAX_KIDS; i++) {
        if (!g_kid[i]) continue;
        vlog("session process %d does not exit: killed", (int)g_kid[i]);
        kill(g_kid[i], SIGKILL);
        waitpid(g_kid[i], NULL, 0);
        g_kid[i] = 0;
    }
}

static void close_stream(void) {
    shutdown(g_cfd, SHUT_WR);
    uint64_t end = now_us() + 500000u;
    char b[512];
    for (uint64_t t = now_us(); t < end; t = now_us()) {
        struct pollfd pf = { g_cfd, POLLIN, 0 };
        if (poll(&pf, 1, (int)((end - t) / 1000) + 1) <= 0 || recv(g_cfd, b, sizeof b, 0) <= 0) break;
    }
}

static void spawn_client(int fd, const int *lis, int web, const sigset_t *unblocked) {
    int slot = -1;
    for (int i = 0; i < MAX_KIDS && slot < 0; i++) if (!g_kid[i]) slot = i;
    if (slot < 0) {
        vlog("too many connections: dropped one");
        close(fd);
        return;
    }
    int busy = !web && kids_alive(1) > 0;
    if (g_kid_cast) atomic_store(&g_kid_cast[slot], 0);
    pid_t parent = getpid();
    pid_t pid = fork();
    if (pid < 0) {
        vlog("cannot fork a session process: %s", strerror(errno));
        close(fd);
        return;
    }
    if (pid == 0) {
        sigprocmask(SIG_SETMASK, unblocked, NULL);
        signal(SIGCHLD, SIG_DFL);
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() != parent) _exit(0);
        for (int k = 0; k < CAST_LISTENERS; k++)
            if (lis[k] >= 0) close(lis[k]);
        close(g_lock);
        g_slot = slot;
        g_cfd = fd;
        g_rx_n = 0;
        g_end[0] = 0;
        atomic_store(&g_stop, g_exit);
        if (web == 2) {
            char err[160];
            g_tls = tls_accept(&g_tls_server, fd, TLS_HANDSHAKE_MS, &g_exit, err, sizeof err);
            if (!g_tls) {
                vlog("https: %s", err);
                _exit(0);
            }
        }
        if (web) http_session();
        else session(busy ? "another PC is already casting: one at a time" : NULL);
        if (g_tls) tls_close(g_tls, TLS_CLOSE_MS);
        g_tls = NULL;
        close_stream();
        _exit(0);
    }
    struct sockaddr_in peer;
    socklen_t pl = sizeof peer;
    g_kid_addr[slot][0] = 0;
    if (getpeername(fd, (struct sockaddr *)&peer, &pl) == 0 && peer.sin_family == AF_INET)
        inet_ntop(AF_INET, &peer.sin_addr, g_kid_addr[slot], sizeof g_kid_addr[slot]);
    close(fd);
    g_kid[slot] = pid;
    g_kid_busy[slot] = busy || web;
    vlog("%s connected: session process %d%s", web == 2 ? "https browser" : web ? "browser" : "PC", (int)pid, busy ? " (refused: busy)" : "");
}

static const char *data_dir(void) {
    const char *d = getenv("TG_DATA_DIR");
    return d && *d ? d : TG_PATH_DATA "/screencast";
}

static int tls_start(const net_link_t *link) {
    static char issued[INET_ADDRSTRLEN];
    if (!strcmp(issued, link->ip)) return 0;
    struct in_addr a;
    char err[200], fp[TLS_FINGERPRINT_HEX];
    if (inet_pton(AF_INET, link->ip, &a) != 1) {
        vlog("no https viewer: %s is not an IPv4 address", link->ip);
        return -1;
    }
    uint32_t ip = ntohl(a.s_addr);
    int created = tls_server_open(&g_tls_server, data_dir(), &ip, 1, err, sizeof err);
    if (created < 0) {
        vlog("no https viewer: %s", err);
        return -1;
    }
    tls_ca_fingerprint(&g_tls_server.ca, fp);
    vlog("https: %s CA, SHA-256 %s, certificate for %s", created ? "new" : "saved", fp, link->ip);
    snprintf(issued, sizeof issued, "%s", link->ip);
    return 0;
}

/* A link this bridge brought up goes down with it unless the user wants it left: leave_up on, or auto for a joined
 * network. Only that link: one the user brought up again meanwhile stays (net_ask_release). */
static void link_release(const cast_cfg_t *cfg, const net_link_t *link) {
    if (atomic_load(&g_sh->stop_link)) {
        vlog("taking the network down (stop asked for it)");
        net_ask_down();
        return;
    }
    if (!link->changed) return;
    int leave = cfg->leave == LEAVE_ON || (cfg->leave == LEAVE_AUTO && !strcmp(link->mode, "join"));
    if (leave) {
        vlog("leaving the network up (%s)", link->mode);
        return;
    }
    int r = net_ask_release(link);
    if (r == 0) vlog("left the network up: its link is no longer the one this bridge brought up");
    else if (r < 0) vlog("cannot take the network down (holder %s)", link->holder[0] ? link->holder : "unknown");
}

static void sampler_poll(void) {
    if (g_sampler) {
        int st;
        pid_t r = waitpid(g_sampler, &st, WNOHANG);
        if (r == 0) return;
        g_sampler = 0;
    }
    uint64_t now = now_us();
    uint64_t wanted = atomic_load(&g_sh->status_us);
    if (!wanted || now - wanted > STATUS_WANTED_US || now - atomic_load(&g_sh->wifi_us) < SIGNAL_EVERY_US) return;
    pid_t pid = fork();
    if (pid < 0) return;
    if (pid == 0) {
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        signal(SIGCHLD, SIG_DFL);
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        char peer[sizeof g_sh->peer], json[STATUS_WIFI_MAX + 64];
        snprintf(peer, sizeof peer, "%s", g_sh->peer);
        if (net_ask_signal(peer, json, sizeof json) == 0) status_wifi_store(g_sh, json, now_us());
        _exit(0);
    }
    g_sampler = pid;
}

/* Our encoder failed in this process (status.h, bridge_reexec_due): start the bridge again in place (same pid and name,
 * so tgd, bridge.pid and the menu entry still see it; bridge_exec_self) for a fresh draw. Returns only when that
 * fails: 0. */
static int reexec(const net_link_t *link) {
    char env[96];
    snprintf(env, sizeof env, "%d %d %s", g_reexecs + 1, link->changed, link->holder[0] ? link->holder : "-");
    vlog("encoder %s: starting again (%d of %d)", atomic_load(&g_sh->enc_failed) == ENC_FAIL_SLOW ? "slow" : "died",
         g_reexecs + 1, BRIDGE_REEXEC_MAX);
    if (g_log) fflush(g_log);
    setenv(REEXEC_ENV, env, 1);
    bridge_exec_self(g_argv);
    unsetenv(REEXEC_ENV);
    vlog("cannot start again: %s", strerror(errno));
    return 0;
}

static const char *const LISTENER[CAST_LISTENERS] = { "stream (TCP)", "discovery (UDP)", "browser viewer (TCP)", "https viewer (TCP)" };

/* The listeners on the ports the settings name now (they are live): opened, moved or closed; sessions already open
 * go on. at[k]: the port listener k was last set to. The TCP listeners take the link's address only; discovery
 * binds all addresses (a directed broadcast reaches only those) and answers on the link's interface. */
static void relisten(int *lis, int *at, const net_link_t *link) {
    static char last[CAST_LISTENERS][200];
    cast_cfg_t c;
    cast_config(&c);
    for (int k = 0; k < CAST_LISTENERS; k++) {
        int port = cast_listen_port(&c, k);
        if (port == at[k]) continue;
        if (lis[k] >= 0) close(lis[k]);
        lis[k] = -1;
        at[k] = port;
        char msg[200];
        int e = 0;
        snprintf(msg, sizeof msg, "%s", port ? "no certificate" : "off");
        if (port && (k != CAST_HTTPS || tls_start(link) == 0)) {
            lis[k] = k == CAST_DISCOVERY ? net_discovery_open(port, msg, sizeof msg) : net_listen(link->ip, port, msg, sizeof msg);
            e = errno;
        }
        if (k == CAST_HTTPS) {
            g_tls_up = lis[k] >= 0;
            g_tls_port = port;
        }
        if (lis[k] >= 0) {
            vlog("%s on port %d", LISTENER[k], port);
            last[k][0] = 0;
        } else if (strcmp(msg, last[k])) {
            vlog("%s: %s", LISTENER[k], msg);
            snprintf(last[k], sizeof last[k], "%s", msg);
        }
        if (lis[k] < 0 && e == EADDRNOTAVAIL && k != CAST_HTTPS) at[k] = -1;
    }
}

static void net_note(const char *text) {
    FILE *f = fopen(tmp_path("net"), "we");
    if (!f) return;
    fprintf(f, "%s\n", text);
    fclose(f);
}

static void net_note_listening(const int *lis, const net_link_t *link) {
    char t[64];
    snprintf(t, sizeof t, "%s%s", lis[CAST_STREAM] >= 0 ? "" : "cannot listen on ", link->ip);
    net_note(t);
}

static void link_follow(net_link_t *link, int *lis, int *at, unsigned *ifindex, int *waiting) {
    net_link_t now;
    if (!net_link_now(&now)) {
        if (!*waiting) {
            vlog("the network link is down: waiting for it to come up again");
            net_note("no network: waiting for it");
        }
        *waiting = 1;
        return;
    }
    if (!strcmp(now.holder, link->holder) && !strcmp(now.ip, link->ip)) {
        if (lis[CAST_STREAM] < 0) {
            relisten(lis, at, link);
            if (lis[CAST_STREAM] >= 0) net_note_listening(lis, link);
        }
        if (*waiting) net_note_listening(lis, link);
        *waiting = 0;
        return;
    }
    *waiting = 0;
    vlog("the network link changed: %s %s, interface %s, address %s", now.link, now.mode, now.ifname, now.ip);
    for (int k = 0; k < CAST_LISTENERS; k++)
        if (k != CAST_DISCOVERY) {
            if (lis[k] >= 0) close(lis[k]);
            lis[k] = at[k] = -1;
        }
    *link = now;
    *ifindex = if_nametoindex(link->ifname);
    relisten(lis, at, link);
    net_note_listening(lis, link);
}

static int serve_net(void) {
    char msg[200] = "";
    net_link_t link;
    cast_cfg_t cfg;
    if (net_ask_up(&g_exit, &link, msg, sizeof msg) < 0) {
        if (g_exit) vlog("stopped while the network came up");
        else {
            vlog("the network is not up: %s", msg);
            net_ask_page();
        }
        return g_exit ? 0 : 1;
    }
    if (g_reexec_link && !strcmp(g_reexec_holder, link.holder)) link.changed = 1;
    else if (g_reexec_link && !link.changed) vlog("the network link was replaced meanwhile: not taking it down");
    vlog("%s %s%s, interface %s, address %s", link.link, link.mode, link.changed ? " (brought up here)" : " (was up)", link.ifname, link.ip);
    unsigned ifindex = if_nametoindex(link.ifname);
    int lis[CAST_LISTENERS], at[CAST_LISTENERS];
    for (int k = 0; k < CAST_LISTENERS; k++) lis[k] = at[k] = -1;
    if (ifindex) relisten(lis, at, &link);
    else vlog("the network's interface is gone");
    if (lis[CAST_STREAM] < 0) {
        for (int k = 0; k < CAST_LISTENERS; k++)
            if (lis[k] >= 0) close(lis[k]);
        cast_config(&cfg);
        link_release(&cfg, &link);
        return 1;
    }
    void *shared = mmap(NULL, MAX_KIDS * sizeof *g_kid_cast, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    g_kid_cast = shared == MAP_FAILED ? NULL : shared;
    ready_write();
    net_note_listening(lis, &link);

    sigset_t block, unblocked;
    sigemptyset(&block);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGINT);
    sigaddset(&block, SIGCHLD);
    struct sigaction ch;
    memset(&ch, 0, sizeof ch);
    ch.sa_handler = on_child;
    sigaction(SIGCHLD, &ch, NULL);
    sigprocmask(SIG_BLOCK, &block, &unblocked);
    uint64_t active = now_us();
    int rc = 0;
    int viewers = -1, waiting = 0, seen_fps = -1;
    unsigned seen_kbit = 0;
    while (!g_exit) {
        reap_kids();
        int nv = kids_casting();
        if (nv) active = now_us();
        int fps = nv ? atomic_load(&g_sh->fps) : 0;
        unsigned kbit = nv ? atomic_load(&g_sh->kbit_s) : 0;
        if (nv != viewers || fps != seen_fps || kbit != seen_kbit) {
            viewers = nv;
            seen_fps = fps;
            seen_kbit = kbit;
            FILE *vf = fopen(tmp_path("viewers.tmp"), "we");
            if (vf) {
                fprintf(vf, "%d %d %u\n", nv, fps, kbit);
                if (fclose(vf) == 0) rename(tmp_path("viewers.tmp"), tmp_path("viewers"));
            }
            cast_status(1, nv, fps, kbit);
        }
        uint64_t seen = atomic_load(&g_sh->activity_us);
        if (seen > active) active = seen;
        sampler_poll();
        if (bridge_reexec_due(atomic_load(&g_sh->enc_failed), kids_alive(0) + (g_sampler != 0), g_reexecs, BRIDGE_REEXEC_MAX)) {
            rc = RC_REEXEC;
            break;
        }
        if (now_us() - active >= NET_IDLE_S * 1000000ull) {
            vlog("no PC for %d s: leaving", NET_IDLE_S);
            break;
        }
        link_follow(&link, lis, at, &ifindex, &waiting);
        relisten(lis, at, &link);
        struct pollfd pf[CAST_LISTENERS];
        for (int k = 0; k < CAST_LISTENERS; k++) pf[k] = (struct pollfd){ lis[k], POLLIN, 0 };
        struct timespec ts = { 1, 0 };
        int r = ppoll(pf, CAST_LISTENERS, &ts, &unblocked);
        if (r < 0 && errno != EINTR) { vlog("poll: %s", strerror(errno)); rc = 1; break; }
        if (r <= 0) continue;
        for (int k = 0; k < CAST_LISTENERS; k++) {
            if (lis[k] < 0 || !pf[k].revents) continue;
            if (pf[k].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                vlog("the %s stopped: its socket failed", LISTENER[k]);
                close(lis[k]);
                lis[k] = -1;
                if (k == CAST_HTTPS) g_tls_up = 0;
                continue;
            }
            if (k == CAST_DISCOVERY) {
                if (net_discovery_handle(lis[k], at[CAST_STREAM], ifindex) > 0) active = now_us();
                continue;
            }
            int fd = net_accept(lis[k]);
            if (fd >= 0 && k != CAST_STREAM && !net_peer_local(fd)) {
                vlog("%s connection from outside the local networks: dropped", LISTENER[k]);
                close(fd);
            } else if (fd >= 0) {
                spawn_client(fd, lis, k == CAST_STREAM ? 0 : k - CAST_HTTP + 1, &unblocked);
            } else if (errno != EAGAIN && errno != EINTR && errno != ECONNABORTED && errno != EPROTO) {
                vlog("%s accept: %s", LISTENER[k], strerror(errno));
                usleep(200000);
            }
        }
    }
    sigprocmask(SIG_SETMASK, &unblocked, NULL);
    signal(SIGCHLD, SIG_DFL);
    vlog("stopping");
    ready_remove();
    for (int k = 0; k < CAST_LISTENERS; k++)
        if (lis[k] >= 0) close(lis[k]);
    if (g_sampler) {
        kill(g_sampler, SIGKILL);
        waitpid(g_sampler, NULL, 0);
        g_sampler = 0;
    }
    stop_kids();
    unlink(tmp_path("viewers"));
    unlink(tmp_path("net"));
    if (rc == RC_REEXEC) rc = reexec(&link);
    cast_config(&cfg);
    link_release(&cfg, &link);
    return rc;
}

int main(int argc, char **argv) {
    int usb = 0, toggle = 0, stop = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "usb")) usb = 1;
        else if (!strcmp(argv[i], "toggle")) toggle = 1;
        else if (!strcmp(argv[i], "stop")) stop = 1;
        else {
            fprintf(stderr, "usage: %s [usb] [toggle] [stop] (the PC chooses the source, size and rate in its HELO)\n", argv[0]);
            return 2;
        }
    }
    g_argv = argv;
    const char *again = getenv(REEXEC_ENV);
    if (again) {
        if (sscanf(again, "%d %d %47s", &g_reexecs, &g_reexec_link, g_reexec_holder) != 3 || g_reexecs < 1) g_reexecs = BRIDGE_REEXEC_MAX;
        unsetenv(REEXEC_ENV);
    }
    /* core.menu appends a launch request's args to the entry's ("toggle"): the CLI's and panel's "usb" launch must
     * replace a running bridge, not stop it */
    if (usb) toggle = 0;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;         /* no SA_RESTART: blocking calls return */
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    /* held from before the takeover to exit: two launches cannot both find no bridge and start one */
    g_lock = open(tmp_path("bridge.lock"), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (g_lock < 0) {
        fprintf(stderr, "[screencast] cannot open %s: %s\n", tmp_path("bridge.lock"), strerror(errno));
        return 1;
    }
    uint64_t deadline = now_us() + 2 * EXIT_WAIT_S * 1000000ull;
    int stopped = 0, stuck = 0;
    while (flock(g_lock, LOCK_EX | LOCK_NB) < 0) {
        if (errno != EWOULDBLOCK && errno != EINTR) {
            fprintf(stderr, "[screencast] cannot lock bridge.lock: %s\n", strerror(errno));
            return 1;
        }
        if (g_exit) return 0;
        int prev = take_over();         /* 0: the holder has not written bridge.pid yet */
        if (prev < 0 || now_us() >= deadline) {
            stuck = 1;
            break;
        }
        stopped |= prev > 0;
        if (toggle && !stop && prev > 0) {
            fprintf(stderr, "[screencast] stopped the running Screen Cast bridge\n");
            return 0;
        }
        if (!prev) usleep(50000);
    }
    if (stop) {
        fprintf(stderr, "[screencast] %s; taking the network down\n", stuck ? "the running Screen Cast bridge does not exit" : stopped ? "stopped the running Screen Cast bridge" : "no Screen Cast bridge was running");
        net_ask_down();
        return stuck;
    }
    if (stuck) {
        fprintf(stderr, "[screencast] the running Screen Cast bridge does not exit\n");
        return 1;
    }
    pid_write(g_pidfile, sizeof g_pidfile, "bridge.pid");
    cast_status(0, 0, 0, 0);
    const char *log = tmp_path(TG_FILE_BRIDGE_LOG);   /* the PC reads it for a refusal's reason (web/cast.ts) */
    char prevlog[300];
    snprintf(prevlog, sizeof prevlog, "%s.1", log);
    if (!g_reexecs) rename(log, prevlog);
    g_log = fopen(log, g_reexecs ? "ae" : "we");

    void *page = mmap(NULL, sizeof *g_sh, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (page != MAP_FAILED) g_sh = page;
    atomic_store(&g_sh->ctl_fps, -1);
    atomic_store(&g_sh->ctl_mbit, -1);
    g_start_us = now_us();
    if (g_reexecs) vlog("started again (%d of %d)", g_reexecs, BRIDGE_REEXEC_MAX);
    if (!usb) g_net = net_wanted();
    vlog("mode %s", usb ? "usb (asked)" : g_net ? "network" : "usb (network mode off)");
    int rc;
    if (g_net) {
        g_helo_s = NET_HELO_S;
        rc = serve_net();
    } else {
        rc = serve_usb();
    }
    unlink(tmp_path(TG_HOME_STATUS));
    pid_remove(g_pidfile);
    if (g_log) fclose(g_log);
    /* DJI's client library keeps binder threads that outlive disconnect and touch its statics:
     * leave without running exit handlers */
    if (g_live_used) _exit(rc);
    return rc;
}
