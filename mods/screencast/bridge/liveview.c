// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * The liveview source: the encoded stream dji_media_server already makes for the phone app
 * (drone video + OSD, H.264 Annex-B), read as a receiver of its media data channel (MDC).
 *
 * DJI's client libraries are loaded at run time from TG_PATH_DJI_LIB_DIR (nothing of theirs is
 * built in or shipped). Their entry points are C functions without a public header; the call
 * shapes are declared below, the registration values are in contract/device.json ("liveview").
 * Buffers arrive on a binder thread through a callback and are released by the library when it
 * returns, so the callback copies each access unit out and the sender thread takes them from a
 * bounded queue. When the PC cannot keep up the queue is dropped and the stream resumes at the
 * next access unit that starts with SPS/PPS (an IDR frame, about every 0.7 s): the PC never
 * sees a gap inside a GOP.
 */
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "bridge.h"
#include "mdc.h"
#include "tg_contract.h"

/* duss_stream_buffer fields the receiver reads */
#define SB_MEM_HANDLE 0x20      /* u64: mapped with duss_hal_mem_map */
#define SB_PAYLOAD_LEN 0x40     /* u32 */
#define SB_EXTRA_OFF 0x54       /* u32: SPS+PPS of an IDR frame, behind the payload */
#define SB_EXTRA_LEN 0x58       /* u32 */
#define EXTRA_MAX TG_LIMIT_LIVEVIEW_EXTRA_MAX

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static au_t g_q[TG_LIMIT_LIVEVIEW_QUEUE_MAX];
static int g_head, g_count;
static size_t g_bytes;
static int g_need_key = 1, g_open, g_dead;
static unsigned long g_dropped, g_callbacks;
static void *g_svc, *g_rx;

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static void flush_locked(void) {
    for (; g_count; g_count--, g_head = (g_head + 1) % TG_LIMIT_LIVEVIEW_QUEUE_MAX) {
        free(g_q[g_head].data);
        g_dropped++;
    }
    g_bytes = 0;
}

/* An access unit that never reaches the queue: the frames that depend on it are useless to the
 * PC, which sees no gap in seq, so the stream resumes at the next IDR frame. */
static void lost(void) {
    pthread_mutex_lock(&g_mu);
    if (g_open) {
        g_dropped++;
        g_need_key = 1;
    }
    pthread_mutex_unlock(&g_mu);
}

static void on_buffer(void *attr, void *buf, int flag, void *ctx) {
    (void)attr; (void)flag; (void)ctx;
    uint8_t *sb = NULL;
    if (mdc.buffer_get_sb(buf, (void **)&sb) != 0 || !sb) return;
    uint64_t mh = rd64(sb + SB_MEM_HANDLE);
    uint32_t len = rd32(sb + SB_PAYLOAD_LEN), eo = rd32(sb + SB_EXTRA_OFF), es = rd32(sb + SB_EXTRA_LEN);
    if (!len) return;
    pthread_mutex_lock(&g_mu);
    g_callbacks++;
    pthread_mutex_unlock(&g_mu);
    if (len > TG_LIMIT_LIVEVIEW_AU_MAX) { lost(); return; }
    if (es && (es > EXTRA_MAX || eo < len || eo - len > EXTRA_MAX)) es = 0;
    uint8_t *va = NULL;
    if (mdc.mem_map(mh, (void **)&va) != 0 || !va) { lost(); return; }
    uint8_t *au = malloc((size_t)es + len);
    if (au) {
        if (es) memcpy(au, va + eo, es);
        memcpy(au + es, va, len);
    }
    mdc.mem_unmap(mh);
    if (!au) { lost(); return; }
    /* a decodable start: SPS ahead of the IDR slice */
    int key = es > 4 && (au[4] & 31) == 7;
    size_t n = (size_t)es + len;
    pthread_mutex_lock(&g_mu);
    int keep = g_open;
    if (keep && (g_count == TG_LIMIT_LIVEVIEW_QUEUE_MAX || g_bytes + n > TG_LIMIT_LIVEVIEW_QUEUE_BYTES)) {
        flush_locked();                 /* the PC is behind: start over at the next IDR frame */
        g_need_key = 1;
    }
    if (keep && g_need_key && !key) { keep = 0; g_dropped++; }
    if (!keep) {
        pthread_mutex_unlock(&g_mu);
        free(au);
        return;
    }
    g_need_key = 0;
    g_q[(g_head + g_count++) % TG_LIMIT_LIVEVIEW_QUEUE_MAX] = (au_t){ au, n, now_us(), key };
    g_bytes += n;
    pthread_cond_signal(&g_cv);
    pthread_mutex_unlock(&g_mu);
}

static void on_channel_changed(void *attr, void *chan, void *ctx) {
    (void)attr; (void)chan; (void)ctx;
    vlog("liveview: the channel changed");
}

static void on_status(int status, void *user) {
    (void)user;
    if (status != 1) return;            /* 1: the service died */
    pthread_mutex_lock(&g_mu);
    g_dead = 1;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
}

int liveview_open(char *why, size_t n) {
    char r[160];
    if (mdc_load(r, sizeof r) < 0) { snprintf(why, n, "liveview: %s", r); return -1; }
    pthread_mutex_lock(&g_mu);
    g_head = g_count = 0;
    g_bytes = 0;
    g_need_key = 1;
    g_dead = 0;
    g_dropped = g_callbacks = 0;
    g_open = 1;
    pthread_mutex_unlock(&g_mu);
    if (mdc.connect(0, on_status, NULL, &g_svc) != 0) {
        snprintf(why, n, "liveview: cannot reach the media data service");
        g_open = 0;
        return -1;
    }
    chan_attr_t ca;
    memset(&ca, 0, sizeof ca);
    ca.type = 0;
    ca.name = TG_LIVEVIEW_CHANNEL;
    ca.device = TG_LIVEVIEW_DEVICE;
    ca.channel_id = TG_LIVEVIEW_CHANNEL_ID;
    ca.pri = TG_LIVEVIEW_PRI;
    ca.periodic = TG_LIVEVIEW_PERIODIC;
    ca.buffer_type = TG_LIVEVIEW_BUFFER_TYPE;
    ca.buffer_size = TG_LIVEVIEW_BUFFER_SIZE;
    ca.buffer_size2 = TG_LIVEVIEW_BUFFER_SIZE2;
    ca.max_buffer_count = TG_LIVEVIEW_MAX_BUFFER_COUNT;
    ca.async_receive = TG_LIVEVIEW_ASYNC_RECEIVE;
    void *chan = NULL;
    if (mdc.get_channel(g_svc, &ca, &chan) != 0 || !chan) {
        snprintf(why, n, "liveview: channel %s is not available", TG_LIVEVIEW_CHANNEL);
        liveview_close();
        return -1;
    }
    recv_attr_t ra;
    memset(&ra, 0, sizeof ra);
    ra.name = TG_LIVEVIEW_RECEIVER_NAME;
    ra.channel = chan;
    ra.on_buffer = on_buffer;
    ra.on_channel_changed = on_channel_changed;
    if (mdc.create_receiver(g_svc, &ra, &g_rx) != 0) {
        snprintf(why, n, "liveview: cannot subscribe to channel %s", TG_LIVEVIEW_CHANNEL);
        liveview_close();
        return -1;
    }
    return 0;
}

int liveview_next(au_t *out, int ms) {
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
        g_head = (g_head + 1) % TG_LIMIT_LIVEVIEW_QUEUE_MAX;
        g_count--;
        g_bytes -= out->n;
        r = 1;
    } else {
        r = g_dead ? -1 : 0;
    }
    pthread_mutex_unlock(&g_mu);
    return r;
}

void liveview_counters(lv_counters_t *c) {
    pthread_mutex_lock(&g_mu);
    c->callbacks = g_callbacks;
    c->dropped = g_dropped;
    c->queue = (unsigned)g_count;
    c->t = now_us();
    pthread_mutex_unlock(&g_mu);
}

void liveview_restart(void) {
    pthread_mutex_lock(&g_mu);
    flush_locked();
    g_need_key = 1;
    pthread_mutex_unlock(&g_mu);
}

void liveview_close(void) {
    pthread_mutex_lock(&g_mu);
    g_open = 0;
    pthread_mutex_unlock(&g_mu);
    if (g_rx) mdc.receiver_release(g_rx);
    if (g_svc) mdc.disconnect(g_svc);
    g_rx = g_svc = NULL;
    pthread_mutex_lock(&g_mu);
    flush_locked();
    pthread_mutex_unlock(&g_mu);
}
