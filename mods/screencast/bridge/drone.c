// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * The drone source: the camera picture without OSD, menus or picture-in-picture, as the decoded
 * NV12 frames (duss_frame_buffer) of the media server's wireless-decoder channel, read as a
 * receiver of its media data channel (see mdc.h; registration values under "liveview_clean" in
 * contract/device.json).
 *
 * Frames arrive on a binder thread through a callback and are released by the library when it
 * returns, so the callback copies the planes out (decimated by the requested scale, and at the
 * requested rate on average) into a small queue; the sender thread takes them from it.
 * The callback never waits for the sender: the queue holds the newest frames only (the contract sets its depth, 1 by default), so the delay stays one frame.
 */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "bridge.h"
#include "mdc.h"
#include "tg_contract.h"

/* duss_frame_buffer fields (as hwdec.c in pcdisplay) */
#define FB_MEM_HANDLE 0x20      /* u64: mapped with duss_hal_mem_map */
#define FB_FORMAT 0x28          /* u32: 2 = NV12 */
#define FB_TS 0x30              /* u64 */
#define FB_W 0x38
#define FB_H 0x3c
#define FB_STRIDE 0x40
#define FB_UV_STRIDE 0x5c
#define FB_UV_OFF 0x60
#define FB_PLANES 0xb0
#define FMT_NV12 2
#define DIM_MAX TG_LIMIT_LIVEVIEW_CLEAN_DIM_MAX

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static dframe_t g_q[TG_LIVEVIEW_CLEAN_QUEUE_FRAMES];
static int g_head, g_count;
static int g_open, g_dead, g_scale = 1;
static unsigned g_gen;                  /* the subscription: a frame of an earlier one never queues */
static uint64_t g_period_us, g_next_us;
static unsigned long g_dropped, g_callbacks, g_bad;
static int g_described;
static void *g_svc, *g_rx;

/* rounded up, so N periods are never shorter than N/fps seconds */
static uint64_t period_us(int fps) { return (1000000u + (uint64_t)fps - 1) / (uint64_t)fps; }

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static void on_buffer(void *attr, void *buf, int flag, void *ctx) {
    (void)attr; (void)flag; (void)ctx;
    uint8_t *fb = NULL;
    if (mdc.buffer_get_fb(buf, (void **)&fb) != 0 || !fb) return;
    uint32_t fmt = rd32(fb + FB_FORMAT), w = rd32(fb + FB_W), h = rd32(fb + FB_H), st = rd32(fb + FB_STRIDE),
             uvs = rd32(fb + FB_UV_STRIDE), uvo = rd32(fb + FB_UV_OFF), planes = rd32(fb + FB_PLANES);
    uint64_t mh = rd64(fb + FB_MEM_HANDLE);
    pthread_mutex_lock(&g_mu);
    g_callbacks++;
    int keep = g_open;
    unsigned gen = g_gen;
    int describe = !g_described;
    g_described = 1;
    uint64_t t = now_us(), arrived = t;   /* the frame's stamp: copy times vary, slots do not */
    /* The rate is an average: slots are one period apart, a frame takes the first open one, and a
     * late frame does not move the next slot (the ~50 fps source would otherwise give 25 of 30
     * fps). So two frames may come less than a period apart, but any N periods hold at most N+1. */
    if (keep && t < g_next_us) {
        keep = 0;
        g_dropped++;
    } else if (keep) {
        /* the slot is taken here, not when the copy is queued: two callbacks at once get one */
        g_next_us = g_next_us + g_period_us > t ? g_next_us + g_period_us : t + g_period_us;
    }
    pthread_mutex_unlock(&g_mu);
    if (describe)
        vlog("drone: first frame format %u, %ux%u, stride %u, uv stride %u, uv offset %u, %u planes", fmt, w, h, st, uvs, uvo, planes);
    if (!keep) return;
    const uint32_t s = (uint32_t)g_scale;
    /* A consistent NV12 layout and a frame within our buffers. Whether the planes fit the mapping
     * is not checked: duss_hal_mem_map gives no length, so the decoder's descriptor is trusted. */
    if (fmt != FMT_NV12 || w < 2 * s || h < 2 * s || w > DIM_MAX || h > DIM_MAX || (w | h) & 1 || st < w || uvs < w ||
        uvo < (uint64_t)st * h || (size_t)w * h * 3 / 2 > TG_LIVEVIEW_CLEAN_FRAME_MAX) {
        pthread_mutex_lock(&g_mu);
        g_bad++;
        pthread_mutex_unlock(&g_mu);
        return;
    }
    uint8_t *va = NULL;
    if (mdc.mem_map(mh, (void **)&va) != 0 || !va) return;
    const uint32_t ow = w / s & ~1u, oh = h / s & ~1u;
    uint8_t *out = malloc((size_t)ow * oh * 3 / 2);
    if (out) {
        /* the frame memory is uncached: read each wanted row with one bulk copy, then pick from the copy */
        uint8_t row[DIM_MAX], *d = out;
        for (uint32_t y = 0; y < oh; y++, d += ow) {
            if (s == 1) { memcpy(d, va + (size_t)y * st, ow); continue; }
            memcpy(row, va + (size_t)y * s * st, w);
            for (uint32_t x = 0; x < ow; x++) d[x] = row[x * s];
        }
        for (uint32_t y = 0; y < oh / 2; y++, d += ow) {
            if (s == 1) { memcpy(d, va + uvo + (size_t)y * uvs, ow); continue; }
            memcpy(row, va + uvo + (size_t)y * s * uvs, w);
            for (uint32_t x = 0; x < ow; x += 2) memcpy(d + x, row + (size_t)x * s, 2);
        }
    }
    mdc.mem_unmap(mh);
    if (!out) return;
    pthread_mutex_lock(&g_mu);
    if (!g_open || gen != g_gen) {
        pthread_mutex_unlock(&g_mu);
        free(out);
        return;
    }
    if (g_count == TG_LIVEVIEW_CLEAN_QUEUE_FRAMES) {    /* the PC is behind: the oldest goes */
        free(g_q[g_head].data);
        g_head = (g_head + 1) % TG_LIVEVIEW_CLEAN_QUEUE_FRAMES;
        g_count--;
        g_dropped++;
    }
    g_q[(g_head + g_count++) % TG_LIVEVIEW_CLEAN_QUEUE_FRAMES] = (dframe_t){ out, (size_t)ow * oh * 3 / 2, (int)ow, (int)oh, arrived };
    pthread_cond_signal(&g_cv);
    pthread_mutex_unlock(&g_mu);
}

static void on_channel_changed(void *attr, void *chan, void *ctx) {
    (void)attr; (void)chan; (void)ctx;
    vlog("drone: the channel changed");
}

static void on_status(int status, void *user) {
    (void)user;
    if (status != 1) return;            /* 1: the service died */
    pthread_mutex_lock(&g_mu);
    g_dead = 1;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
}

static void flush_locked(void) {
    for (; g_count; g_count--, g_head = (g_head + 1) % TG_LIVEVIEW_CLEAN_QUEUE_FRAMES) free(g_q[g_head].data);
}

/* After this no frame of the released subscription is queued, and none is left in the queue: a
 * callback still running then carries the old generation. */
static void detach(void) {
    if (g_rx) mdc.receiver_release(g_rx);
    g_rx = NULL;
    pthread_mutex_lock(&g_mu);
    g_gen++;
    flush_locked();
    pthread_mutex_unlock(&g_mu);
}

static int attach(const char *name, int id, char *why, size_t n) {
    chan_attr_t ca;
    memset(&ca, 0, sizeof ca);
    ca.type = 0;
    ca.name = name;
    ca.device = TG_LIVEVIEW_CLEAN_DEVICE;
    ca.channel_id = id;
    ca.pri = TG_LIVEVIEW_CLEAN_PRI;
    ca.periodic = TG_LIVEVIEW_CLEAN_PERIODIC;
    ca.buffer_type = TG_LIVEVIEW_CLEAN_BUFFER_TYPE;
    ca.buffer_size = TG_LIVEVIEW_CLEAN_BUFFER_SIZE;
    ca.buffer_size2 = TG_LIVEVIEW_CLEAN_BUFFER_SIZE2;
    ca.max_buffer_count = TG_LIVEVIEW_CLEAN_MAX_BUFFER_COUNT;
    ca.async_receive = TG_LIVEVIEW_CLEAN_ASYNC_RECEIVE;
    void *chan = NULL;
    if (mdc.get_channel(g_svc, &ca, &chan) != 0 || !chan) {
        snprintf(why, n, "drone: channel %s is not available", name);
        return -1;
    }
    recv_attr_t ra;
    memset(&ra, 0, sizeof ra);
    ra.name = TG_LIVEVIEW_CLEAN_RECEIVER_NAME;
    ra.channel = chan;
    ra.on_buffer = on_buffer;
    ra.on_channel_changed = on_channel_changed;
    if (mdc.create_receiver(g_svc, &ra, &g_rx) != 0) {
        snprintf(why, n, "drone: cannot subscribe to channel %s", name);
        return -1;
    }
    return 0;
}

/* a signal does not wake a condition wait: the stop request is looked at every 100 ms */
static int wait_first(int ms) {
    uint64_t end = now_us() + (uint64_t)ms * 1000u;
    pthread_mutex_lock(&g_mu);
    while (!g_count && !g_dead && !stopping()) {
        uint64_t t = now_us();
        if (t >= end) break;
        uint64_t step = end - t < 100000u ? end - t : 100000u;
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += (long)(step * 1000u);
        while (ts.tv_nsec >= 1000000000L) { ts.tv_nsec -= 1000000000L; ts.tv_sec++; }
        pthread_cond_timedwait(&g_cv, &g_mu, &ts);
    }
    int r = g_count;
    pthread_mutex_unlock(&g_mu);
    return r;
}

int drone_open(int scale, int fps, char *why, size_t n) {
    char r[160];
    if (mdc_load(r, sizeof r) < 0) { snprintf(why, n, "drone: %s", r); return -1; }
    pthread_mutex_lock(&g_mu);
    g_head = g_count = 0;
    g_dead = 0;
    g_dropped = g_callbacks = g_bad = 0;
    g_described = 0;
    g_scale = scale;
    g_period_us = period_us(fps);
    g_next_us = 0;
    g_open = 1;
    pthread_mutex_unlock(&g_mu);
    if (mdc.connect(0, on_status, NULL, &g_svc) != 0) {
        snprintf(why, n, "drone: cannot reach the media data service");
        g_open = 0;
        return -1;
    }
    const struct { const char *name; int id; } chans[] = {
        { TG_LIVEVIEW_CLEAN_CHANNEL, TG_LIVEVIEW_CLEAN_CHANNEL_ID },
        { TG_LIVEVIEW_CLEAN_FALLBACK_CHANNEL, TG_LIVEVIEW_CLEAN_FALLBACK_CHANNEL_ID },
    };
    char last[200] = "";
    for (int i = 0; i < 2; i++) {
        if (attach(chans[i].name, chans[i].id, last, sizeof last) < 0) { vlog("%s", last); continue; }
        if (wait_first(TG_LIVEVIEW_CLEAN_FIRST_FRAME_MS)) { vlog("drone: frames from %s", chans[i].name); return 0; }
        detach();
        if (stopping()) { snprintf(last, sizeof last, "drone: stopped"); break; }
        snprintf(last, sizeof last, "drone: no video within %d s (is the air unit linked and sending?)",
                 TG_LIVEVIEW_CLEAN_FIRST_FRAME_MS / 1000);
        vlog("drone: %s gave no frame", chans[i].name);
    }
    snprintf(why, n, "%s", last);
    drone_close();
    return -1;
}

int drone_next(dframe_t *out, int ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_nsec -= 1000000000L; ts.tv_sec++; }
    pthread_mutex_lock(&g_mu);
    while (!g_count && !g_dead) if (pthread_cond_timedwait(&g_cv, &g_mu, &ts) == ETIMEDOUT) break;
    int r;
    if (g_count) {
        *out = g_q[g_head];
        g_head = (g_head + 1) % TG_LIVEVIEW_CLEAN_QUEUE_FRAMES;
        g_count--;
        r = 1;
    } else {
        r = g_dead ? -1 : 0;
    }
    pthread_mutex_unlock(&g_mu);
    return r;
}

void drone_counters(lv_counters_t *c) {
    pthread_mutex_lock(&g_mu);
    c->callbacks = g_callbacks;
    c->dropped = g_dropped + g_bad;
    c->queue = (unsigned)g_count;
    c->t = now_us();
    pthread_mutex_unlock(&g_mu);
}

void drone_close(void) {
    pthread_mutex_lock(&g_mu);
    g_open = 0;
    pthread_mutex_unlock(&g_mu);
    detach();
    if (g_svc) mdc.disconnect(g_svc);
    g_svc = NULL;
    pthread_mutex_lock(&g_mu);
    flush_locked();
    pthread_mutex_unlock(&g_mu);
}
