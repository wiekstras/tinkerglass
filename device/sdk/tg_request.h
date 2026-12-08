/*
 * tg_request.h — requests one process leaves for another in run/ (contract files.$launch): one file
 * per request, "<prefix><writer>-<pid>-<n>", so no request ever replaces another.
 *
 * Writer: tg_request_prepare writes ".<name>" (readers skip dot names), tg_request_publish renames
 * it into place; tg_request_put does both. The request is taken once its file is gone; a writer
 * that gives up unlinks its own file, and only that one.
 * Reader: tg_request_list finds the published ones, tg_request_take claims one by renaming exactly
 * that file away (to ".taken-<name>") before reading it; tg_request_drop discards all of them.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef TG_REQUEST_H
#define TG_REQUEST_H

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define TG_REQUEST_PATH 512
#define TG_REQUEST_MAX 16   /* taken per turn; more wait for the next */

/* "<dir>/<base>" → "<dir>/<dot><base>" */
static inline int tg_request_aside(const char *path, const char *dot, char *out, size_t n) {
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    return snprintf(out, n, "%.*s%s%s", (int)(base - path), path, dot, base) < (int)n ? 0 : -1;
}

/* prefix: "<dir>/<base>" (a contract name under its directory); path: the name it gets */
static inline int tg_request_prepare(const char *prefix, const char *writer, const void *data, size_t len,
                                     char *path, size_t n) {
    static unsigned seq;
    unsigned k = __atomic_add_fetch(&seq, 1, __ATOMIC_RELAXED);
    char hidden[TG_REQUEST_PATH];
    if (snprintf(path, n, "%s%s-%d-%u", prefix, writer, (int)getpid(), k) >= (int)n ||
        tg_request_aside(path, ".", hidden, sizeof hidden) < 0) { errno = ENAMETOOLONG; return -1; }
    int fd = open(hidden, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    const char *p = data;
    while (len) {
        ssize_t w = write(fd, p, len);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { int e = errno; close(fd); unlink(hidden); errno = e; return -1; }
        p += w; len -= (size_t)w;
    }
    if (close(fd) < 0) { int e = errno; unlink(hidden); errno = e; return -1; }
    return 0;
}

static inline int tg_request_publish(const char *path) {
    char hidden[TG_REQUEST_PATH];
    if (tg_request_aside(path, ".", hidden, sizeof hidden) < 0) { errno = ENAMETOOLONG; return -1; }
    if (rename(hidden, path) == 0) return 0;
    int e = errno;
    unlink(hidden);
    errno = e;
    return -1;
}

static inline int tg_request_put(const char *prefix, const char *writer, const void *data, size_t len,
                                 char *path, size_t n) {
    return tg_request_prepare(prefix, writer, data, len, path, n) < 0 ? -1 : tg_request_publish(path);
}

static inline int tg_request_cmp(const void *a, const void *b) { return strcmp(a, b); }

/* the published requests under prefix, sorted; returns how many (at most max) */
static inline int tg_request_list(const char *prefix, char paths[][TG_REQUEST_PATH], int max) {
    char dir[TG_REQUEST_PATH];
    const char *base = strrchr(prefix, '/');
    if (!base || snprintf(dir, sizeof dir, "%.*s", (int)(base - prefix), prefix) >= (int)sizeof dir) return 0;
    base++;
    DIR *d = opendir(dir);
    if (!d) return 0;
    int n = 0;
    for (struct dirent *e; n < max && (e = readdir(d));)
        if (!strncmp(e->d_name, base, strlen(base)) &&
            snprintf(paths[n], TG_REQUEST_PATH, "%s/%s", dir, e->d_name) < TG_REQUEST_PATH) n++;
    closedir(d);
    qsort(paths, (size_t)n, TG_REQUEST_PATH, tg_request_cmp);
    return n;
}

/* Claim and read one request: its length, or -1 when it is gone (taken or withdrawn) or unreadable. */
static inline long tg_request_take(const char *path, char *buf, size_t cap) {
    char taken[TG_REQUEST_PATH];
    if (tg_request_aside(path, ".taken-", taken, sizeof taken) < 0 || rename(path, taken) < 0) return -1;
    int fd = open(taken, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    struct stat st;
    ssize_t n = -1;
    if (fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode))
        do n = read(fd, buf, cap - 1); while (n < 0 && errno == EINTR);
    if (fd >= 0) close(fd);
    unlink(taken);
    if (n < 0) return -1;
    buf[n] = 0;
    return n;
}

/* Take every published request unread: they were meant for a reader that is gone. Batch after
 * batch while one takes anything (a request that cannot be renamed away stays listed). */
static inline void tg_request_drop(const char *prefix) {
    char paths[TG_REQUEST_MAX][TG_REQUEST_PATH], taken[TG_REQUEST_PATH];
    for (int moved = 1; moved;) {
        int n = tg_request_list(prefix, paths, TG_REQUEST_MAX);
        moved = 0;
        for (int i = 0; i < n; i++)
            if (tg_request_aside(paths[i], ".taken-", taken, sizeof taken) == 0 && rename(paths[i], taken) == 0) {
                unlink(taken);
                moved = 1;
            }
    }
}

#endif
