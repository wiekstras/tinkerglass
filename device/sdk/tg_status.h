/*
 * tg_status.h — a mod's status file: what its Home row and card, the rail's LIVE footer, DEVICES &
 * VIEWERS and its pills by DJI's readouts show (docs/mods.md, Home). The mod declares those in
 * mod.json `home` and writes the file in its run dir (TG_RUN_DIR) whenever its state changes;
 * core.settings and core.display only read it. Lines of key=value, unknown keys skipped:
 *
 *   pid=<n>          the writer: the file counts only while it lives (start=<ticks> pins it
 *                    against a reused pid: field 22 of /proc/<pid>/stat). No pid: always counts.
 *   tone=grey|green|amber|red|blue
 *   value=<text>     the reading (card headline, Home row)
 *   detail=<text>    the line under it
 *   short=<text>     the LIVE footer's word
 *   tag=<text>       a chip on the card
 *   glyph=<name>     instead of the declared glyph (contract home.glyphs)
 *   level=<0..4>     the signal glyph's bars
 *   pill=<glyph> <tone> <count|-> [<level>]   one per declared pill, in order
 *   device=<address>\t<name>   a device on a network the mod runs
 *   viewer=<address>\t<what>   someone watching (what: e.g. "50 fps")
 *
 * Write it whole (tg_status_store: a temporary file renamed over it) and only when it changes:
 * the run dir is on flash.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef TG_STATUS_H
#define TG_STATUS_H

#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "tg_contract.h"

enum { TG_TONE_GREY, TG_TONE_GREEN, TG_TONE_AMBER, TG_TONE_RED, TG_TONE_BLUE };

#define TG_STATUS_TEXT 96

typedef struct {
    char glyph[16];
    int tone, count, level;     /* count -1: none */
} tg_status_pill;

typedef struct {
    char addr[48], name[48];
    int viewer;
} tg_status_peer;

typedef struct {
    long pid;
    unsigned long long start;
    int tone, level;
    char value[TG_STATUS_TEXT], detail[TG_STATUS_TEXT], shortv[24], tag[16], glyph[16];
    tg_status_pill pill[TG_HOME_PILLS];
    int npill;
    tg_status_peer peer[TG_HOME_PEERS];
    int npeer;
} tg_status;

static inline int tg_status_tone(const char *s, size_t n) {
    static const char *const names[] = { "grey", "green", "amber", "red", "blue" };
    for (int i = 0; i < 5; i++)
        if (strlen(names[i]) == n && !strncmp(s, names[i], n)) return i;
    return TG_TONE_GREY;
}

static inline void tg_status_copy(char *dst, size_t cap, const char *src, size_t n) {
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

static inline void tg_status_pill_parse(const char *v, size_t n, tg_status_pill *p) {
    char b[96], *save = NULL;
    tg_status_copy(b, sizeof b, v, n);
    char *glyph = strtok_r(b, " \t", &save), *tone = strtok_r(NULL, " \t", &save);
    p->count = -1;
    if (!glyph || !tone) return;
    snprintf(p->glyph, sizeof p->glyph, "%s", glyph);
    p->tone = tg_status_tone(tone, strlen(tone));
    char *count = strtok_r(NULL, " \t", &save), *level = strtok_r(NULL, " \t", &save), *end;
    if (count && *count != '-') {
        long k = strtol(count, &end, 10);
        if (!*end && k >= 0) p->count = k > 999 ? 999 : (int)k;
    }
    if (level) {
        long k = strtol(level, &end, 10);
        if (!*end && k > 0) p->level = k > 4 ? 4 : (int)k;
    }
}

/* text: the file's content, NUL-terminated */
static inline void tg_status_parse(const char *text, tg_status *s) {
    memset(s, 0, sizeof *s);
    for (const char *l = text; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL) {
        size_t len = strcspn(l, "\n"), k = strcspn(l, "=\n");
        if (k >= len) continue;
        const char *v = l + k + 1;
        size_t vn = len - k - 1;
        if (vn && v[vn - 1] == '\r') vn--;
#define TG_KEY(name) (k == sizeof name - 1 && !strncmp(l, name, k))
        if (TG_KEY("pid") || TG_KEY("start") || TG_KEY("level")) {
            /* strtoull must not skip into the next line when this value is empty. */
            char *end = (char *)v;
            unsigned long long num = *v >= '0' && *v <= '9' ? strtoull(v, &end, 10) : 0;
            int valid = vn && end == v + vn;
            if (TG_KEY("pid")) s->pid = valid && num <= LONG_MAX ? (long)num : -1;
            else if (TG_KEY("start")) s->start = valid ? num : 0;
            else s->level = !valid ? 0 : num > 4 ? 4 : (int)num;
        } else if (TG_KEY("tone")) s->tone = tg_status_tone(v, vn);
        else if (TG_KEY("value")) tg_status_copy(s->value, sizeof s->value, v, vn);
        else if (TG_KEY("detail")) tg_status_copy(s->detail, sizeof s->detail, v, vn);
        else if (TG_KEY("short")) tg_status_copy(s->shortv, sizeof s->shortv, v, vn);
        else if (TG_KEY("tag")) tg_status_copy(s->tag, sizeof s->tag, v, vn);
        else if (TG_KEY("glyph")) tg_status_copy(s->glyph, sizeof s->glyph, v, vn);
        else if (TG_KEY("pill") && s->npill < TG_HOME_PILLS) tg_status_pill_parse(v, vn, &s->pill[s->npill++]);
        else if ((TG_KEY("device") || TG_KEY("viewer")) && s->npeer < TG_HOME_PEERS) {
            tg_status_peer *p = &s->peer[s->npeer];
            size_t a = strcspn(v, "\t\r\n");
            if (!a || a > vn) continue;
            tg_status_copy(p->addr, sizeof p->addr, v, a);
            if (a < vn) tg_status_copy(p->name, sizeof p->name, v + a + 1, vn - a - 1);
            p->viewer = l[0] == 'v';
            s->npeer++;
        }
#undef TG_KEY
    }
}

/* whether the writer the file names still runs: stat is /proc/<pid>/stat's text, NULL when unreadable */
static inline int tg_status_alive(const tg_status *s, const char *stat) {
    if (!s->pid) return 1;
    if (s->pid < 2 || !stat) return 0;
    const char *rp = strrchr(stat, ')');
    if (!rp || rp[1] != ' ' || rp[2] == 'Z' || !rp[2]) return 0;
    if (!s->start) return 1;
    const char *p = rp + 2;
    for (int field = 3; field < 22 && p; field++) p = strchr(p, ' ') ? strchr(p, ' ') + 1 : NULL;
    return p && strtoull(p, NULL, 10) == s->start;
}

/* A mod names these files: a FIFO or a device there must not block the reader (O_NONBLOCK, and
 * only regular files are read). Also for the console's log tails and toggle state files. */
static inline int tg_status_open(const char *path) {
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    struct stat st;
    if (fd >= 0 && (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode))) { close(fd); errno = EINVAL; fd = -1; }
    return fd;
}

static inline int tg_status_read(const char *path, char *buf, size_t cap) {
    int fd = tg_status_open(path);
    if (fd < 0) return -1;
    ssize_t n;
    do n = read(fd, buf, cap - 1); while (n < 0 && errno == EINTR);
    close(fd);
    if (n < 0) return -1;
    buf[n] = 0;
    return 0;
}

/* 1: new snapshot; 0: unchanged; -1: unavailable. Check the writer even on a cache hit. */
static inline int tg_status_load(const char *path, struct stat *last, tg_status *s) {
    struct stat st;
    if (stat(path, &st) < 0 || !S_ISREG(st.st_mode)) { last->st_ino = 0; return -1; }
#ifdef __APPLE__
    struct timespec a = st.st_mtimespec, b = last->st_mtimespec;
#else
    struct timespec a = st.st_mtim, b = last->st_mtim;
#endif
    if (st.st_ino == last->st_ino && st.st_size == last->st_size && a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec) return 0;
    char buf[TG_HOME_STATUS_MAX + 1];
    if (tg_status_read(path, buf, sizeof buf) < 0) return -1;
    tg_status_parse(buf, s);
    *last = st;
    return 1;
}

static inline int tg_status_writer_alive(const tg_status *s) {
    if (s->pid <= 1) return s->pid == 0;
    char path[48], proc[512];
    snprintf(path, sizeof path, "/proc/%ld/stat", s->pid);
    return tg_status_read(path, proc, sizeof proc) == 0 && tg_status_alive(s, proc);
}

/* the whole file at once: a reader never sees half of it */
static inline int tg_status_store(const char *path, const char *text) {
    char tmp[512];
    size_t n = strlen(text);
    if (snprintf(tmp, sizeof tmp, "%s.%d.tmp", path, (int)getpid()) >= (int)sizeof tmp) return -1;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    int ok = write(fd, text, n) == (ssize_t)n;
    if (close(fd) < 0) ok = 0;
    if (!ok || rename(tmp, path) < 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

#endif
