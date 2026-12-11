/*
 * analog_conf.h — Shared 5.8 GHz band tables, persistent analog.conf,
 * scan-results.txt parser, and daemon path helpers for Recked Analog.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef RK_ANALOG_CONF_H
#define RK_ANALOG_CONF_H

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef _WIN32
#include <sys/file.h>
#include <unistd.h>
#else
#include <io.h>
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef strtok_r
#define strtok_r strtok_s
#endif
#endif
#include <sys/stat.h>

#ifndef RK_ANALOG_IPC
#define RK_ANALOG_IPC "/dev/recked-analog"
#endif

#ifndef RK_DEFAULT_DATA_DIR
#define RK_DEFAULT_DATA_DIR "/data/tinkerglass/data/twotoz_analog"
#endif

#ifndef RK_DEFAULT_RUN_DIR
#define RK_DEFAULT_RUN_DIR "/data/tinkerglass/run/twotoz_analog"
#endif

#define RK_NUM_BANDS 7
#define RK_SCAN_MAX  64

static const char RK_BAND_LETTERS[RK_NUM_BANDS + 1] = "ABEFRLH";
static const char *const RK_BAND_NAMES[RK_NUM_BANDS] = {
    "A (Boscam A)", "B (Boscam B)", "E (Edge/Air)", "F (Fatshark)",
    "R (Raceband)", "L (Lowband)",  "H (Highband)",
};
static const uint16_t RK_BAND_FREQ[RK_NUM_BANDS][8] = {
    { 5865, 5845, 5825, 5805, 5785, 5765, 5745, 5725 }, /* A */
    { 5733, 5752, 5771, 5790, 5809, 5828, 5847, 5866 }, /* B */
    { 5705, 5685, 5665, 5645, 5885, 5905, 5925, 5945 }, /* E */
    { 5740, 5760, 5780, 5800, 5820, 5840, 5860, 5880 }, /* F */
    { 5658, 5695, 5732, 5769, 5806, 5843, 5880, 5917 }, /* R */
    { 5362, 5399, 5436, 5473, 5510, 5547, 5584, 5621 }, /* L */
    { 5653, 5703, 5753, 5803, 5853, 5903, 5953, 6003 }, /* H */
};

typedef struct {
    int band;       /* 0..6 ('R' = 4 default) */
    int channel;    /* 0..7 ('5' = 4 default -> 5806) */
    int freq;       /* MHz */
    int locked;     /* 1 once a user has picked/tuned a channel */
    int quad;       /* 0 classic, 1 quadversity */
    int rf_assist;  /* 1 search-hold + slow dc-cal on, 0 stock */
    int std;        /* 0 auto, 1 ntsc, 2 pal */
    int scan_all;   /* 0 common (A/B/E/F/R), 1 all (A..H) */
} rk_conf_t;

typedef struct {
    int band, ch, freq, dbm, hit, rms_x100;
} rk_scan_ent_t;

typedef struct {
    int n, hits;
    rk_scan_ent_t e[RK_SCAN_MAX];
} rk_scan_list_t;

static inline void rk_data_dir_path(char *out, size_t n, const char *name)
{
    const char *dir = getenv("TG_DATA_DIR");
    if (!dir || !*dir) dir = RK_DEFAULT_DATA_DIR;
    snprintf(out, n, "%s/%s", dir, name);
}

static inline void rk_run_dir_path(char *out, size_t n, const char *name)
{
    const char *dir = getenv("TG_RUN_DIR");
    if (!dir || !*dir) dir = RK_DEFAULT_RUN_DIR;
    snprintf(out, n, "%s/%s", dir, name);
}

static inline long rk_read_text(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t r = read(fd, buf, cap - 1);
    close(fd);
    if (r < 0) return -1;
    buf[r] = 0;
    return (long)r;
}

#ifndef _WIN32
static inline int rk_queue_receiver_command(const char *dir, const char *line, const char **step)
{
    char lock_path[320], cmd_path[320], tmp[320];
    if (snprintf(lock_path, sizeof lock_path, "%s/command.lock", dir) >= (int)sizeof lock_path ||
        snprintf(cmd_path, sizeof cmd_path, "%s/analog.cmd", dir) >= (int)sizeof cmd_path ||
        snprintf(tmp, sizeof tmp, "%s/.command-XXXXXX", dir) >= (int)sizeof tmp) {
        *step = "command path";
        return -ENAMETOOLONG;
    }
    *step = "open lock";
    int lock = open(lock_path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (lock < 0) return -errno;

    *step = "queue busy";
    int error = EBUSY;
    for (int attempt = 0; attempt < 25; ++attempt) {
        if (flock(lock, LOCK_EX | LOCK_NB) < 0) {
            if (errno != EWOULDBLOCK && errno != EINTR) {
                *step = "lock command";
                error = errno;
                break;
            }
        } else {
            struct stat pending;
            if (lstat(cmd_path, &pending) < 0) {
                if (errno == ENOENT) {
                    error = 0;
                    break;
                }
                *step = "check queue";
                error = errno;
                break;
            }
            flock(lock, LOCK_UN);
        }
        nanosleep(&(const struct timespec){ .tv_nsec = 20000000 }, NULL);
    }
    if (error) {
        close(lock);
        return -error;
    }

    // Writers serialize the empty-slot check and rename. The daemon only removes the slot.
    *step = "create command";
    int fd = mkstemp(tmp);
    if (fd < 0) {
        error = errno;
    } else {
        *step = "write command";
        size_t left = strlen(line);
        while (left) {
            ssize_t n = write(fd, line, left);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { error = n < 0 ? errno : EIO; break; }
            line += n;
            left -= (size_t)n;
        }
        if (close(fd) < 0 && !error) error = errno;
        if (!error) {
            *step = "publish command";
            if (rename(tmp, cmd_path) < 0) error = errno;
        }
        if (error) unlink(tmp);
    }
    close(lock);
    return -error;
}

static inline void rk_command_error(char *out, size_t len, const char *action, const char *step, int code)
{
    snprintf(out, len, "%s failed (%s, errno %d): %s", action, step, -code, strerror(-code));
}
#endif

static inline int rk_write_atomic(const char *path, const void *buf, size_t len)
{
    char tmp[320];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;
    int ok = 1;
    while (off < len) {
        ssize_t w = write(fd, p + off, len - off);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            ok = 0;
            break;
        }
        off += (size_t)w;
    }
    if (close(fd) != 0) ok = 0;
    if (!ok || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

static inline const char *rk_kv_find(const char *text, const char *key)
{
    size_t n = strlen(key);
    for (const char *p = text; p && *p; ) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        if (len > n && !memcmp(p, key, n) && p[n] == '=') return p + n + 1;
        p = eol ? eol + 1 : NULL;
    }
    return NULL;
}

static inline int rk_kv_int(const char *text, const char *key, int dflt)
{
    const char *v = rk_kv_find(text, key);
    return v ? atoi(v) : dflt;
}

static inline int rk_band_index(char ch)
{
    for (int i = 0; i < RK_NUM_BANDS; i++)
        if (RK_BAND_LETTERS[i] == ch) return i;
    return -1;
}

static inline void rk_conf_parse(rk_conf_t *c, const char *text)
{
    c->band = 4;      /* R */
    c->channel = 4;   /* R5 = 5806 */
    c->freq = 5806;
    c->locked = 0;
    c->quad = 0;
    c->rf_assist = 1;
    c->std = 0;
    c->scan_all = 0;
    if (!text) return;

    const char *b = rk_kv_find(text, "band");
    if (b) {
        int bi = rk_band_index(*b);
        if (bi >= 0) c->band = bi;
    }
    int ch = rk_kv_int(text, "channel", 4);
    if (ch >= 0 && ch < 8) c->channel = ch;
    int freq = rk_kv_int(text, "freq_mhz", 0);
    if (freq >= 4900 && freq <= 6100) c->freq = freq;
    else c->freq = RK_BAND_FREQ[c->band][c->channel];
    c->locked = rk_kv_int(text, "locked", 0) ? 1 : 0;

    const char *dm = rk_kv_find(text, "demod");
    if (dm && !strncmp(dm, "quadversity", 11)) c->quad = 1;
    else if (dm && !strncmp(dm, "classic", 7)) c->quad = 0;

    c->rf_assist = rk_kv_int(text, "rf_assist", 1) ? 1 : 0;
    const char *st = rk_kv_find(text, "std");
    if (st && !strncmp(st, "pal", 3)) c->std = 2;
    else if (st && !strncmp(st, "ntsc", 4)) c->std = 1;
    c->scan_all = rk_kv_int(text, "scan_all", 0) ? 1 : 0;
}

static inline int rk_conf_load(rk_conf_t *c)
{
    char path[280], text[4096];
    rk_data_dir_path(path, sizeof path, "analog.conf");
    long n = rk_read_text(path, text, sizeof text);
    rk_conf_parse(c, n >= 0 ? text : "");
    return n >= 0 ? 0 : -1;
}

static inline int rk_conf_save(const rk_conf_t *c)
{
    char path[280], lpath[296], buf[512];
    rk_data_dir_path(path, sizeof path, "analog.conf");
    snprintf(lpath, sizeof lpath, "%s.lock", path);
#ifndef _WIN32
    int lfd = open(lpath, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (lfd >= 0) (void)flock(lfd, LOCK_EX);
#endif

    int b = (c->band >= 0 && c->band < RK_NUM_BANDS) ? c->band : 4;
    int ch = (c->channel >= 0 && c->channel < 8) ? c->channel : 4;
    int freq = (c->freq >= 4900 && c->freq <= 6100) ? c->freq : RK_BAND_FREQ[b][ch];
    const char *std_str = c->std == 2 ? "pal" : (c->std == 1 ? "ntsc" : "auto");
    int len = snprintf(buf, sizeof buf,
        "mode=1\nband=%c\nchannel=%d\nfreq_mhz=%d\nlocked=%d\ndemod=%s\nrf_assist=%d\nstd=%s\nscan_all=%d\n",
        RK_BAND_LETTERS[b], ch, freq, c->locked ? 1 : 0,
        c->quad ? "quadversity" : "classic", c->rf_assist ? 1 : 0, std_str, c->scan_all ? 1 : 0);
    int rc = (len > 0 && (size_t)len < sizeof buf) ? rk_write_atomic(path, buf, (size_t)len) : -1;
#ifndef _WIN32
    if (lfd >= 0) close(lfd);
#endif
    return rc;
}

static inline int rk_fixed2_parse(const char *p)
{
    int v = 0;
    while (*p >= '0' && *p <= '9') {
        if (v < 1000000) v = v * 10 + (*p - '0');
        p++;
    }
    if (*p != '.') return v * 100;
    p++;
    int f = 0, n = 0;
    while (n < 2 && *p >= '0' && *p <= '9') { f = f * 10 + (*p - '0'); p++; n++; }
    while (n++ < 2) f *= 10;
    return v * 100 + f;
}

static inline void rk_scan_insert(rk_scan_list_t *out, const rk_scan_ent_t *e)
{
    for (int i = 0; i < out->n; i++) {
        if (out->e[i].band == e->band && out->e[i].ch == e->ch) {
            out->hits -= out->e[i].hit;
            out->e[i] = *e;
            out->hits += e->hit;
            return;
        }
    }
    if (out->n >= RK_SCAN_MAX) return;
    int at = out->n;
    while (at > 0 && (out->e[at - 1].hit != e->hit ? e->hit : out->e[at - 1].rms_x100 < e->rms_x100))
        at--;
    memmove(&out->e[at + 1], &out->e[at], (size_t)(out->n - at) * sizeof *e);
    out->e[at] = *e;
    out->n++;
    out->hits += e->hit;
}

static inline int rk_scan_parse(rk_scan_list_t *out, const char *text)
{
    memset(out, 0, sizeof *out);
    if (!text || !*text) return 0;
    char *buf = strdup(text);
    if (!buf) return -1;
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *tok[10], *ls = NULL;
        int nt = 0;
        for (char *t = strtok_r(line, " \t\r", &ls); t && nt < 10; t = strtok_r(NULL, " \t\r", &ls))
            tok[nt++] = t;
        if (nt < 7 || tok[0][0] == '#' || tok[0][1] != 0) continue;
        rk_scan_ent_t e;
        e.band = rk_band_index(tok[0][0]);
        e.ch = atoi(tok[1]) - 1;
        e.freq = atoi(tok[2]);
        if (e.band < 0 || e.ch < 0 || e.ch > 7 || e.freq < 4900 || e.freq > 6100) continue;
        e.rms_x100 = rk_fixed2_parse(tok[4]);
        e.dbm = atoi(tok[nt - 2]);
        if (e.dbm < -120) e.dbm = -120;
        if (e.dbm > 0) e.dbm = 0;
        e.hit = atoi(tok[nt - 1]) != 0;
        rk_scan_insert(out, &e);
    }
    free(buf);
    return out->n;
}

#endif
