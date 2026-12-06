/*
 * Install transaction. The host uploads an extracted version to the stage dir:
 *
 *   <stage>/index          the index of the new version (see index.h)
 *   <stage>/files/<path>   every file the index lists
 *
 * commit verifies every hash before touching /vendor, writes the new version
 * next to the running one, labels it, swaps `current` atomically and puts
 * /vendor back to read-only. An interruption before the swap leaves the old
 * version in place. The previous version stays until `finalize` (after the
 * new one reported healthy) or `rollback`.
 *
 * A version that goes is renamed into the trash (.trash-<boot>-<n>-<dir>) in the
 * vendor root, never deleted in place: a renamed file stays linked, so whatever
 * still runs or maps it cannot keep /vendor from going read-only (ext4 refuses
 * that while an unlinked file is in use). commit, finalize, rollback and
 * uninstall empty the trash of what nothing can run from: entries of an earlier
 * boot and entries whose version lock (run/versions/<dir>, tgc_version_hold)
 * nobody holds; the rest waits for the next of them (never the boot). /vendor is
 * read-write only to rename into the trash and to delete: waiting for a lock
 * happens with /vendor read-only.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "tgd.h"
#include "boot.h"
#include "remote.h"

/* RAM installs (--ram) write into a tmpfs that tgd mounts over the vendor
 * root: no init rc, gone after a reboot. g_ram is set while the vendor root is
 * that tmpfs; then "vendor rw/ro" are no-ops. */
static int g_ram;

static int vendor_rw(void) { return g_ram ? 0 : plat_remount(TG_PATH_VENDOR_MOUNT, 1); }

/* What pins /vendor when it cannot go read-only, for the error the host shows. */
static char g_ro_note[400];

/* Processes whose deleted executable or mapping lies in the vendor tree: an unlinked inode that
 * is still open makes ext4 refuse the remount. */
static void note_pins(int err) {
    char root[TGC_PATH_MAX], pins[300] = "";
    tgc_path(root, sizeof root, TG_PATH_VENDOR_ROOT);
    size_t rl = strlen(root), len = 0;
    int denied = 0;
    snprintf(g_ro_note, sizeof g_ro_note, "%s%s", err ? ": " : "", err ? strerror(err) : "");
    DIR *pd = opendir("/proc");
    if (!pd) return;
    struct dirent *e;
    while (len < sizeof pins - 1 && (e = readdir(pd))) {
        if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
        char mp[64], last[TGC_PATH_MAX] = "", *line = NULL;
        size_t cap = 0;
        snprintf(mp, sizeof mp, "/proc/%s/maps", e->d_name);
        FILE *f = fopen(mp, "r");
        if (!f) { denied++; continue; }
        while (len < sizeof pins - 1 && getline(&line, &cap, f) > 0) {
            char *p = strstr(line, root), *del = strstr(line, " (deleted)");
            if (!p || !del || p > del || p[rl] != '/') continue;
            *del = 0;
            if (!strcmp(last, p)) continue;
            snprintf(last, sizeof last, "%s", p);
            len += (size_t)snprintf(pins + len, sizeof pins - len, "%spid %s %s", len ? "; " : "", e->d_name, p);
        }
        free(line);
        fclose(f);
    }
    closedir(pd);
    size_t n = strlen(g_ro_note);
    if (pins[0]) snprintf(g_ro_note + n, sizeof g_ro_note - n, " (pinned by deleted files still in use: %s)", pins);
    else if (denied) snprintf(g_ro_note + n, sizeof g_ro_note - n, " (cannot tell what pins it: /proc of %d processes is not readable)", denied);
}

/* Put /vendor back to read-only and verify it. */
static int vendor_ro_real(void) {
    sync();
    errno = 0;
    int r = plat_remount(TG_PATH_VENDOR_MOUNT, 0), e = errno;
    if (r < 0 || plat_is_ro(TG_PATH_VENDOR_MOUNT) != 1) {
        note_pins(e);
        tgc_log('E', "tgd", "/vendor is NOT read-only%s", g_ro_note);
        return -1;
    }
    return 0;
}

/* Always called on the way out of a /vendor write. */
static int vendor_ro(void) { return g_ram ? 0 : vendor_ro_real(); }

/* After a read-write remount that did not happen: /vendor still has to be read-only. -1 when it
 * is not (and could not be put back). */
static int vendor_still_ro(void) {
    return g_ram || plat_is_ro(TG_PATH_VENDOR_MOUNT) == 1 || vendor_ro() == 0 ? 0 : -1;
}

/* A directory on /vendor (or in the RAM root), mode and label from the contract. */
static int vendor_dir(const char *real, mode_t mode, const char *label) {
    char why[300];
    int r = tree_dir(real, mode, label, 1, 0, why, sizeof why);
    if (r != 0) tgc_log('E', "tgd", "%s", why);
    return r == 0 ? 0 : -1;
}

/* mkdir -p for the parents of `rel` inside `base`. */
static int make_parents(const char *base, const char *rel) {
    char tmp[TGC_PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s", rel);
    for (char *s = tmp; (s = strchr(s, '/')); s++) {
        *s = 0;
        char d[TGC_PATH_MAX];
        snprintf(d, sizeof d, "%s/%s", base, tmp);
        if (!tgc_is_dir(d) && vendor_dir(d, TG_TREE_VENDOR_MODE, TG_TREE_VENDOR_LABEL) < 0) return -1;
        *s = '/';
    }
    return 0;
}

static void vendor_root(char *out, size_t n) { tgc_path(out, n, TG_PATH_VENDOR_ROOT); }

/* Start a RAM install: mount a tmpfs over the vendor root. The mount point
 * must exist on /vendor; creating it (once, empty) is the only /vendor write
 * a RAM install can cause. */
static int enter_ram(char *err, size_t n) {
    char root[TGC_PATH_MAX];
    vendor_root(root, sizeof root);
    if (plat_is_tmpfs(root)) return 0;
    if (!tgc_is_dir(root)) {
        tgc_log('I', "tgd", "creating the empty mount point %s (one time)", TG_PATH_VENDOR_ROOT);
        if (plat_remount(TG_PATH_VENDOR_MOUNT, 1) < 0) {
            vendor_ro_real();
            snprintf(err, n, "cannot remount /vendor read-write");
            return -1;
        }
        int r = vendor_dir(root, TG_TREE_VENDOR_MODE, TG_TREE_VENDOR_LABEL);
        if (vendor_ro_real() < 0) { snprintf(err, n, "/vendor is NOT read-only"); return -1; }
        if (r < 0) { snprintf(err, n, "cannot create %s", TG_PATH_VENDOR_ROOT); return -1; }
    }
    if (plat_mount_tmpfs(root, TG_LIMIT_RAM_BYTES) < 0) { snprintf(err, n, "cannot mount a tmpfs on %s", TG_PATH_VENDOR_ROOT); return -1; }
    if (vendor_dir(root, TG_TREE_VENDOR_MODE, TG_TREE_VENDOR_LABEL) < 0) {
        plat_umount(root);
        snprintf(err, n, "cannot label the RAM root");
        return -1;
    }
    tgc_log('I', "tgd", "RAM install area mounted on %s", TG_PATH_VENDOR_ROOT);
    return 0;
}

/* End a RAM install (before a real install or an uninstall): stop its
 * session, stock UI back, unmount. What is on /vendor below shows again. */
static int leave_ram(char *err, size_t n) {
    char root[TGC_PATH_MAX], st[32];
    vendor_root(root, sizeof root);
    if (!plat_is_tmpfs(root)) return 0;
    if (tgd_session_stop(TGD_STOP_WAIT_MS) < 0) { snprintf(err, n, "the RAM session did not stop"); return -1; }
    plat_service_state(TG_INIT_UI_SERVICE, st, sizeof st);
    if (strcmp(st, "running")) plat_service(TG_INIT_UI_SERVICE, 1);
    if (plat_umount(root) < 0) { snprintf(err, n, "cannot unmount the RAM install"); return -1; }
    tgc_log('I', "tgd", "RAM install removed");
    return 0;
}

/* End a RAM try now, as a restart would: its session stops, the stock UI comes
 * back and the version on /vendor (if any) is current again. */
int cmd_leave_ram(void) {
    char err[200];
    int was = tgd_is_ram();
    if (leave_ram(err, sizeof err) < 0) return tgd_fail("%s", err);
    g_ram = 0;
    printf("{\"ok\":true,\"ram\":%s}\n", was ? "true" : "false");
    return 0;
}

int tgd_is_ram(void) {
    char root[TGC_PATH_MAX];
    vendor_root(root, sizeof root);
    return plat_is_tmpfs(root);
}

static int verify_stage(const idx_t *x, const char *stage, long long *total, char *err, int errlen) {
    *total = 0;
    for (int i = 0; i < x->nfiles; i++) {
        char p[TGC_PATH_MAX], hex[65];
        long long size;
        snprintf(p, sizeof p, "%s/files/%s", stage, x->files[i].path);
        if (tgc_sha256_file(p, hex, &size) < 0) {
            snprintf(err, (size_t)errlen, "staged file missing: %s", x->files[i].path);
            return -1;
        }
        if (size != x->files[i].size || strcmp(hex, x->files[i].sha)) {
            snprintf(err, (size_t)errlen, "hash mismatch: %s", x->files[i].path);
            return -1;
        }
        *total += size;
    }
    return 0;
}

static int write_version(const idx_t *x, const char *stage, const char *dst, const char *index_src) {
    if (vendor_dir(dst, TG_TREE_VENDOR_MODE, TG_TREE_VENDOR_LABEL) < 0) return -1;
    for (int i = 0; i < x->nfiles; i++) {
        const idx_file *f = &x->files[i];
        char src[TGC_PATH_MAX], out[TGC_PATH_MAX];
        snprintf(src, sizeof src, "%s/files/%s", stage, f->path);
        snprintf(out, sizeof out, "%s/%s", dst, f->path);
        if (make_parents(dst, f->path) < 0) return -1;
        if (tgc_copy_file(src, out, f->mode) < 0) {
            tgc_log('E', "tgd", "copy %s: %s", f->path, strerror(errno));
            return -1;
        }
        if (plat_set_label(out, idx_label_context(f->label)) < 0) return -1;
    }
    char out[TGC_PATH_MAX];
    snprintf(out, sizeof out, "%s/%s", dst, TG_FILE_INDEX);
    if (tgc_copy_file(index_src, out, 0644) < 0 || plat_set_label(out, TG_LABEL_FILE) < 0) return -1;
    char mark[8];
    snprintf(mark, sizeof mark, "%d\n", TGC_HANDOVER);
    snprintf(out, sizeof out, "%s/%s", dst, TG_FILE_HANDOVER);
    if (tgc_write_str(out, mark) < 0 || plat_set_label(out, TG_LABEL_FILE) < 0) return -1;
    return tgc_fsync_dir(dst);
}

/* The boot rc: fixed bytes, the same for every version, at a path that does not
 * move (init reads it through ctl.loadrc). Written before `current` is swapped
 * so a failure leaves the previous version and its rc in place. */
static int install_rc(const char *src) {
    char root[TGC_PATH_MAX], rc[TGC_PATH_MAX], tmp[TGC_PATH_MAX];
    tgc_path(root, sizeof root, TG_PATH_VENDOR_ROOT);
    tgc_path(rc, sizeof rc, TG_PATH_BOOT_RC);
    char want[4096], have[4096];
    long wl = tgc_read(src, want, sizeof want);
    if (wl <= 0) return -1;
    if (tgc_read(rc, have, sizeof have) == wl && !memcmp(want, have, (size_t)wl)) return 0;
    snprintf(tmp, sizeof tmp, "%s.new", rc);
    unlink(tmp);
    if (tgc_copy_file(src, tmp, 0644) < 0 || plat_set_label(tmp, TG_LABEL_FILE) < 0) { unlink(tmp); return -1; }
    if (rename(tmp, rc) < 0) { unlink(tmp); return -1; }
    tgc_fsync_dir(root);
    tgc_log('I', "tgd", "installed %s", TG_PATH_BOOT_RC);
    return 0;
}

static int remove_rc(void) {
    char rc[TGC_PATH_MAX], root[TGC_PATH_MAX];
    tgc_path(rc, sizeof rc, TG_PATH_BOOT_RC);
    if (!tgc_exists(rc)) return 0;
    if (unlink(rc) < 0) return -1;
    tgc_path(root, sizeof root, TG_PATH_VENDOR_ROOT);
    tgc_fsync_dir(root);
    tgc_log('I', "tgd", "removed %s", TG_PATH_BOOT_RC);
    return 0;
}

static int swap_current(const char *dirname) {
    char root[TGC_PATH_MAX], tmp[TGC_PATH_MAX], cur[TGC_PATH_MAX];
    tgc_path(root, sizeof root, TG_PATH_VENDOR_ROOT);
    snprintf(tmp, sizeof tmp, "%s/.current.new", root);
    tgc_path(cur, sizeof cur, TG_PATH_CURRENT);
    unlink(tmp);
    if (symlink(dirname, tmp) < 0) return -1;      /* relative target */
    if (rename(tmp, cur) < 0) { unlink(tmp); return -1; }
    return tgc_fsync_dir(root);
}

/* ---- trash -------------------------------------------------------------------------------- */

#define TRASH ".trash-"
#define NO_BOOT "00000000"

/* This boot: the start of the kernel's boot id, NO_BOOT if unknown. */
static void boot_tag(char out[9]) {
    char p[TGC_PATH_MAX], b[64] = "";
    int n = 0;
    tgc_path(p, sizeof p, "/proc/sys/kernel/random/boot_id");
    if (tgc_read(p, b, sizeof b) > 0)
        for (const char *s = b; *s && n < 8; s++)
            if (isxdigit((unsigned char)*s)) out[n++] = (char)tolower((unsigned char)*s);
    if (n < 8) snprintf(out, 9, NO_BOOT);
    else out[8] = 0;
}

/* Move version dir `name` into the trash. */
static int trash_put(const char *root, const char *name) {
    char from[TGC_PATH_MAX], to[TGC_PATH_MAX], boot[9];
    boot_tag(boot);
    snprintf(from, sizeof from, "%s/%s", root, name);
    errno = EEXIST;
    for (int k = 0; k < TG_LIMIT_TRASH_RENAME_MAX; k++) {
        snprintf(to, sizeof to, "%s/" TRASH "%s-%d-%s", root, boot, k, name);
        if (tgc_exists(to)) { errno = EEXIST; continue; }
        if (rename(from, to) < 0) break;
        tgc_log('I', "tgd", "moved %s to the trash", name);
        return 0;
    }
    tgc_log('E', "tgd", "cannot move %s to the trash: %s", name, strerror(errno));
    return -1;
}

/* ".trash-<boot>-<n>-<dir>" → boot, dir. 0 ok. */
static int trash_parse(const char *entry, char boot[9], const char **dir) {
    if (strncmp(entry, TRASH, strlen(TRASH))) return -1;
    const char *s = entry + strlen(TRASH);
    if (strlen(s) < 10 || s[8] != '-') return -1;
    memcpy(boot, s, 8);
    boot[8] = 0;
    s += 9;
    while (isdigit((unsigned char)*s)) s++;
    if (*s != '-' || !s[1]) return -1;
    *dir = s + 1;
    return 0;
}

/* The version lock of `dir` taken exclusively: the fd when nobody holds it (a missing lock
 * file too: -2), -1 when someone does or it cannot be told. */
static int version_free(const char *dir) {
    char p[TGC_PATH_MAX];
    tgc_join(p, sizeof p, TG_PATH_VERSIONS, dir);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? -2 : -1;
    if (flock(fd, LOCK_EX | LOCK_NB) < 0) { close(fd); return -1; }
    return fd;
}

/* 1 when the lock file at `path` is held and names a version whose lock is held: the
 * process behind it says which version it runs. */
static int names_held_version(const char *path) {
    char v[IDX_TOKEN + 32] = "";
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    int held = flock(fd, LOCK_EX | LOCK_NB) < 0 && errno == EWOULDBLOCK;
    ssize_t r = held ? read(fd, v, sizeof v - 1) : -1;
    close(fd);
    if (r <= 0) return 0;
    v[r] = 0;
    v[strcspn(v, "\n")] = 0;
    if (!tgc_valid_token(v, IDX_TOKEN + 30)) return 0;
    int f = version_free(v);
    if (f >= 0) close(f);
    return f == -1;
}

/* A session or a tg-usbd that does not say which version it runs (one from before version
 * locks, or one that could not take its lock): then no trash of this boot is provably idle. */
static const char *unknown_runner(void) {
    char p[TGC_PATH_MAX], st[32];
    tgc_join(p, sizeof p, TG_PATH_RUN, "session.lock");
    if (tgc_session_running() && !names_held_version(p)) return "a session";
    plat_service_state(TG_INIT_USBD_SERVICE, st, sizeof st);
    tgc_join(p, sizeof p, TG_PATH_RUN, TG_FILE_USBD_LOCK);
    if (st[0] && strcmp(st, "stopped") && !names_held_version(p)) return "tg-usbd";
    return NULL;
}

/* Whose processes hold version locks: versions installed by a tgd that knows them. */
static int has_handover(const char *vdir) {
    char p[TGC_PATH_MAX], v[16];
    snprintf(p, sizeof p, "%s/%s", vdir, TG_FILE_HANDOVER);
    return tgc_read(p, v, sizeof v) > 0 && atoi(v) >= TGC_HANDOVER;
}

enum trash_mode {
    TRASH_IDLE,     /* commit, finalize, rollback: what provably nothing runs from */
    TRASH_STOPPED,  /* uninstall, after the session and tg-usbd stopped and nothing holds a
                     * version: versions from before version locks too */
};

/* How long a prune waits for the programs of a dropped version to let go of its lock (the old
 * session's processes may still be exiting). Host tests may shorten it. */
#ifdef TG_HOST
#define TRASH_WAIT_MS (getenv("TG_TEST_TRASH_WAIT_MS") ? atol(getenv("TG_TEST_TRASH_WAIT_MS")) : TG_LIMIT_TRASH_WAIT_MS)
#else
#define TRASH_WAIT_MS TG_LIMIT_TRASH_WAIT_MS
#endif

/* rm -rf of a trash entry, stopping at the first file that does not go (the entry then stays
 * whole). -1 with the file and the error in why. */
static int trash_rm(const char *path, char *why, size_t n) {
    struct stat st;
    if (lstat(path, &st) < 0) {
        if (errno == ENOENT) return 0;
        goto fail;
    }
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (!d) goto fail;
        struct dirent *e;
        int r = 0;
        while (!r && (e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char c[TGC_PATH_MAX];
            snprintf(c, sizeof c, "%s/%s", path, e->d_name);
            r = trash_rm(c, why, n);
        }
        closedir(d);
        if (r || rmdir(path) == 0) return r;
        goto fail;
    }
    if (unlink(path) == 0) return 0;
fail:
    snprintf(why, n, "cannot remove %s: %s", path, strerror(errno));
    return -1;
}

/* The version dirs the last scan left in the trash (space separated, for the host), and why the
 * first of them stayed. */
static char *g_left;
static size_t g_left_len, g_left_cap;
static char g_left_why[TGC_PATH_MAX + 120];

static void left_reset(void) {
    g_left_len = 0;
    if (g_left) g_left[0] = 0;
}

/* The list grows with the trash: an entry is never cut short or left out. */
static void left_add(const char *dir, const char *why) {
    size_t dl = strlen(dir), need = g_left_len + dl + 2;
    if (need > g_left_cap) {
        size_t cap = g_left_cap ? g_left_cap * 2 : 256;
        while (cap < need) cap *= 2;
        char *n = realloc(g_left, cap);
        if (!n) return;
        g_left = n;
        g_left_cap = cap;
    }
    if (!g_left_len) snprintf(g_left_why, sizeof g_left_why, "%s", why);
    g_left_len += (size_t)sprintf(g_left + g_left_len, "%s%s", g_left_len ? " " : "", dir);
}

/* One pass over the trash entries nothing may still run from. Entries of an earlier boot need
 * only a free version lock; one of this boot also needs no session or tg-usbd of unknown version
 * and (TRASH_IDLE) a version that holds version locks. The directory this process runs from
 * always stays.
 *
 * probe: silent, deletes nothing (/vendor may be read-only), waits for locks (bounded); returns
 * how many entries stay and in *ready how many could go. Otherwise: no wait, deletes (needs
 * /vendor read-write), logs what stays and why; returns how many stay. Both leave in g_left
 * every entry that is still there (after a probe: all of them). */
static int trash_scan(enum trash_mode mode, int probe, int *ready) {
    char root[TGC_PATH_MAX], exe[TGC_PATH_MAX] = "", boot[9];
    vendor_root(root, sizeof root);
    boot_tag(boot);
    ssize_t xl = readlink("/proc/self/exe", exe, sizeof exe - 1);
    exe[xl > 0 ? xl : 0] = 0;
    if (ready) *ready = 0;
    left_reset();
    DIR *d = opendir(root);
    if (!d) return 0;
    const char *unknown = unknown_runner();
    int64_t wait_until = probe ? tgc_mono_ms() + TRASH_WAIT_MS : 0;
    int left = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        char tb[9], p[TGC_PATH_MAX], held[TGC_PATH_MAX + 64], failed[TGC_PATH_MAX + 120];
        const char *dir;
        if (trash_parse(e->d_name, tb, &dir) < 0) continue;
        snprintf(p, sizeof p, "%s/%s", root, e->d_name);
        size_t pl = strlen(p);
        int earlier = strcmp(boot, NO_BOOT) && strcmp(tb, NO_BOOT) && strcmp(tb, boot);
        const char *why = NULL;
        if (!strncmp(exe, p, pl) && exe[pl] == '/') why = "this tgd runs from it";
        else if (!earlier && unknown) why = unknown;
        else if (mode == TRASH_IDLE && !earlier && !has_handover(p)) why = "its version predates version locks";
        int fd = why ? -1 : version_free(dir);
        while (!why && fd == -1 && tgc_mono_ms() < wait_until) {
            tgc_sleep_ms(100);
            fd = version_free(dir);
        }
        if (!why && fd == -1) {
            snprintf(held, sizeof held, "a program of it still holds %s/%s", TG_PATH_VERSIONS, dir);
            why = held;
        }
        if (probe) {
            if (why) left++;
            else if (ready) (*ready)++;
            left_add(dir, why ? why : "not deleted yet");
            if (fd >= 0) close(fd);
            continue;
        }
        if (!why && trash_rm(p, failed, sizeof failed) < 0) why = failed;
        if (why) {
            tgc_log('I', "tgd", "kept %s in the trash (%s%s)", dir, why,
                    why == unknown ? " of unknown version runs" : "");
            left_add(dir, why);
            left++;
        } else {
            tgc_log('I', "tgd", "removed %s", dir);
            if (fd >= 0) {
                char lp[TGC_PATH_MAX];
                tgc_join(lp, sizeof lp, TG_PATH_VERSIONS, dir);
                unlink(lp);
            }
        }
        if (fd >= 0) close(fd);
    }
    closedir(d);
    if (!probe) tgc_fsync_dir(root);
    return left;
}

static int trash_count(void) {
    char root[TGC_PATH_MAX];
    vendor_root(root, sizeof root);
    DIR *d = opendir(root);
    if (!d) return 0;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d))) n += !strncmp(e->d_name, TRASH, strlen(TRASH));
    closedir(d);
    return n;
}

int tgd_trash_count(void) { return trash_count(); }

/* Empty the trash of what nothing runs from (commit, finalize, rollback), with /vendor read-only
 * until something can go: the wait for the programs of a dropped version to let go of its lock
 * (the old session's processes may still be exiting; host tests may shorten it) happens
 * read-only, and /vendor is remounted read-write only for the deletion. Called with /vendor
 * read-only. Returns how many entries stay (g_left names them); *ro_fail is set when /vendor is
 * not read-only afterwards. */
static int trash_settle(int *ro_fail) {
    int ready, stay = trash_scan(TRASH_IDLE, 1, &ready);
    if (!ready) return trash_scan(TRASH_IDLE, 0, NULL);
    if (vendor_rw() < 0) {
        if (vendor_still_ro() < 0) *ro_fail = 1;
        tgc_log('W', "tgd", "cannot remount /vendor read-write; the trash stays");
        return stay + ready;
    }
    int left = trash_scan(TRASH_IDLE, 0, NULL);
    if (vendor_ro() < 0) *ro_fail = 1;
    return left;
}

/* The trash entries that stayed, as a JSON array (the host looks for the version it dropped). */
static void print_left(void) {
    printf("[");
    char *b = g_left_len ? strdup(g_left) : NULL, *save = NULL;
    for (char *t = b ? strtok_r(b, " ", &save) : NULL; t; t = strtok_r(NULL, " ", &save)) {
        if (t != b) printf(",");
        tgc_json_str(stdout, t);
    }
    free(b);
    printf("]");
}

/* The first version dir drop_scan could not move into the trash. */
static char g_drop_failed[96];

/* Version dirs other than `keep1`/`keep2` go to the trash, leftovers of aborted commits (never
 * run) are deleted; act = 0 only counts them. Acting needs /vendor read-write. */
static int drop_scan(const char *keep1, const char *keep2, int act) {
    char root[TGC_PATH_MAX];
    tgc_path(root, sizeof root, TG_PATH_VENDOR_ROOT);
    DIR *d = opendir(root);
    if (!d) return 0;
    struct dirent *e;
    int n = 0;
    while ((e = readdir(d))) {
        if ((keep1 && !strcmp(e->d_name, keep1)) || (keep2 && !strcmp(e->d_name, keep2))) continue;
        int ver = e->d_name[0] == 'v', tmp = !strncmp(e->d_name, ".tmp-", 5);
        if (!ver && !tmp) continue;
        n++;
        if (!act) continue;
        char p[TGC_PATH_MAX];
        snprintf(p, sizeof p, "%s/%s", root, e->d_name);
        if (ver) {
            if (trash_put(root, e->d_name) < 0 && !g_drop_failed[0])
                snprintf(g_drop_failed, sizeof g_drop_failed, "%s", e->d_name);
        } else if (tgc_rm_rf(p) == 0) tgc_log('I', "tgd", "removed %s", e->d_name);
    }
    closedir(d);
    return n;
}

/* drop_scan in a /vendor window of its own, opened only when there is something to drop.
 * -1 when /vendor cannot be remounted read-write; *ro_fail when it is not read-only afterwards. */
static int drop_versions(const char *keep1, const char *keep2, int *ro_fail) {
    if (!drop_scan(keep1, keep2, 0)) return 0;
    if (vendor_rw() < 0) { if (vendor_still_ro() < 0) *ro_fail = 1; return -1; }
    drop_scan(keep1, keep2, 1);
    if (vendor_ro() < 0) *ro_fail = 1;
    return 0;
}

/* rollback and uninstall put the version they run from into the trash: they run from a copy
 * in run/ instead (the copy deletes itself), so this process maps nothing of the vendor tree.
 * Returns only when it already runs from elsewhere or the copy cannot run. */
static void run_outside_vendor(char **argv) {
    char exe[TGC_PATH_MAX], root[TGC_PATH_MAX], run[TGC_PATH_MAX], copy[TGC_PATH_MAX];
    ssize_t r = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (r <= 0) return;
    exe[r] = 0;
    tgc_path(run, sizeof run, TG_PATH_RUN);
    size_t rl = strlen(run);
    if (!strncmp(exe, run, rl) && !strncmp(exe + rl, "/tgd.", 5)) { unlink(exe); return; }
    vendor_root(root, sizeof root);
    rl = strlen(root);
    if (strncmp(exe, root, rl) || exe[rl] != '/' || !tgc_is_dir(run)) return;
    snprintf(copy, sizeof copy, "%s/tgd.%d", run, (int)getpid());
    unlink(copy);
    if (tgc_copy_file(exe, copy, 0755) < 0) return;
    fflush(stdout);
    execv(copy, argv);
    tgc_log('W', "tgd", "cannot run from %s: %s", copy, strerror(errno));
    unlink(copy);
}

/* Room on /vendor for `total` bytes of a new version, with a margin. */
static int vendor_room(long long total) {
    struct statvfs sv;
    char vm[TGC_PATH_MAX];
    tgc_path(vm, sizeof vm, TG_PATH_VENDOR_MOUNT);
    return statvfs(vm, &sv) != 0 || (long long)sv.f_bavail * (long long)sv.f_frsize >= total + 4 * 1024 * 1024;
}

int cmd_commit(const char *stage_arg, int ram) {
    char stage[TGC_PATH_MAX], index_src[TGC_PATH_MAX], err[300];
    tgc_log_echo(0);
    tgc_path(stage, sizeof stage, stage_arg);
    snprintf(index_src, sizeof index_src, "%s/%s", stage, TG_FILE_INDEX);

    idx_t x;
    if (idx_load(&x, index_src, err, sizeof err) < 0) return tgd_fail("index: %s", err);

    long long total;
    if (verify_stage(&x, stage, &total, err, sizeof err) < 0) { idx_free(&x); return tgd_fail("%s", err); }

    char root[TGC_PATH_MAX], dirname[96], prev[96], tmp[TGC_PATH_MAX], dst[TGC_PATH_MAX];
    idx_dirname(&x, dirname, sizeof dirname);
    vendor_root(root, sizeof root);
    snprintf(tmp, sizeof tmp, "%s/.tmp-%s", root, dirname);
    snprintf(dst, sizeof dst, "%s/%s", root, dirname);

    if (ram) {
        if (total > TG_LIMIT_RAM_BYTES / 3) {
            idx_free(&x);
            return tgd_fail("too big for a RAM install (%lld KB)", total / 1024);
        }
    } else if (!vendor_room(total)) {
        /* the trash may hold what made room before: what nothing runs from goes first */
        int ro_fail = 0, stay = tgd_is_ram() || !trash_count() ? 0 : trash_settle(&ro_fail);
        if (ro_fail || !vendor_room(total)) {
            idx_free(&x);
            if (ro_fail) return tgd_fail("/vendor is NOT read-only%s", g_ro_note);
            return tgd_fail("not enough space on /vendor (%lld KB needed%s)", total / 1024,
                            stay ? "; old versions still in use wait in the trash" : "");
        }
    }

    /* switch between RAM and /vendor only after the stage is known good */
    if ((ram ? enter_ram(err, sizeof err) : leave_ram(err, sizeof err)) < 0) { idx_free(&x); return tgd_fail("%s", err); }
    g_ram = ram;
    tgd_current_dir(prev, sizeof prev);

    tgc_log('I', "tgd", "commit %s (%d files, %lld KB)%s", dirname, x.nfiles, total / 1024,
            ram ? " to RAM" : "");
    if (vendor_rw() < 0) { idx_free(&x); vendor_ro(); return tgd_fail("cannot remount /vendor read-write"); }

    int fail = 0, has_rc = x.rc[0] != 0;
    const char *what = "";
    if (!fail && vendor_dir(root, TG_TREE_VENDOR_MODE, TG_TREE_VENDOR_LABEL) < 0) { fail = 1; what = "create vendor root"; }
    int same = !fail && tgc_is_dir(dst);   /* identical content is already installed */
    if (!fail && !same) {
        tgc_rm_rf(tmp);
        if (write_version(&x, stage, tmp, index_src) < 0 || rename(tmp, dst) < 0) {
            fail = 1; what = "write version";
            tgc_rm_rf(tmp);
        }
        tgc_fsync_dir(root);
    }
    /* the boot rc is inert until `tgd arm` plants the trigger; a RAM install
     * must not leave one behind, its /vendor tree disappears on reboot */
    if (!fail && !ram && x.rc[0]) {
        char rcsrc[TGC_PATH_MAX];
        snprintf(rcsrc, sizeof rcsrc, "%s/%s", dst, x.rc);
        if (install_rc(rcsrc) < 0) { fail = 1; what = "install boot rc"; }
    } else if (!fail && !ram && remove_rc() < 0) {
        fail = 1; what = "remove boot rc";
    }
    if (!fail && swap_current(dirname) < 0) { fail = 1; what = "swap current"; }
    if (!fail) drop_scan(dirname, strcmp(prev, dirname) ? prev : NULL, 1);
    int ro_fail = vendor_ro() < 0, trash = 0;
    if (!fail && !ro_fail) trash = trash_settle(&ro_fail);

    char terr[300] = "";
    if (!fail && tgd_tree_ensure(&x, terr, sizeof terr) != 0) tgc_log('E', "tgd", "data tree: %s", terr);
    if (!fail) {
        char b[300], p[TGC_PATH_MAX];
        tgd_build_id(b, sizeof b);
        strncat(b, "\n", sizeof b - strlen(b) - 1);
        tgc_join(p, sizeof p, TG_PATH_STATE, TG_FILE_BUILD);
        tgc_write_str(p, b);
        if (!ram && !has_rc) {   /* no boot rc installed → nothing can be armed */
            tgc_join(p, sizeof p, TG_PATH_STATE, TG_FILE_ARMED);
            unlink(p);
            boot_trigger_remove();
        }
        tgc_rm_rf(stage);
    }
    idx_free(&x);
    if (fail) return tgd_fail("commit failed: %s%s", what, ro_fail ? "; /vendor is NOT read-only" : "");
    if (ro_fail) return tgd_fail("installed, but /vendor is NOT read-only%s", g_ro_note);
    printf("{\"ok\":true,\"dir\":\"%s\",\"previous\":", dirname);
    tgc_json_str(stdout, prev[0] && strcmp(prev, dirname) ? prev : NULL);
    printf(",\"boot_start\":%s,\"ram\":%s,\"trash\":%d,\"tree\":", has_rc && !ram ? "true" : "false", ram ? "true" : "false", trash);
    tgc_json_str(stdout, terr[0] ? terr : NULL);
    printf("}\n");
    return 0;
}

int cmd_finalize(void) {
    char cur[96];
    g_ram = tgd_is_ram();
    tgd_current_dir(cur, sizeof cur);
    if (!cur[0]) return tgd_fail("nothing installed");
    int ro_fail = 0;
    g_drop_failed[0] = 0;
    if (drop_versions(cur, NULL, &ro_fail) < 0) return tgd_fail("cannot remount /vendor read-write");
    int trash = ro_fail ? trash_count() : trash_settle(&ro_fail);
    /* with nothing to drop or delete /vendor was never opened: it still has to be read-only */
    if (!ro_fail && vendor_still_ro() < 0) ro_fail = 1;
    if (ro_fail) return tgd_fail("/vendor is NOT read-only%s", g_ro_note);
    if (g_drop_failed[0]) return tgd_fail("cannot move %s into the trash", g_drop_failed);
    printf("{\"ok\":true,\"kept\":\"%s\",\"trash\":%d,\"left\":", cur, trash);
    print_left();
    printf("}\n");
    return 0;
}

int cmd_rollback(char **argv) {
    char cur[96], other[96] = "", root[TGC_PATH_MAX];
    run_outside_vendor(argv);
    g_ram = tgd_is_ram();
    tgd_current_dir(cur, sizeof cur);
    tgc_path(root, sizeof root, TG_PATH_VENDOR_ROOT);
    DIR *d = opendir(root);
    if (!d) return tgd_fail("nothing installed");
    struct dirent *e;
    int n = 0;
    while ((e = readdir(d)))
        if (e->d_name[0] == 'v' && strcmp(e->d_name, cur)) { snprintf(other, sizeof other, "%s", e->d_name); n++; }
    closedir(d);
    if (n != 1) return tgd_fail(n ? "more than one other version" : "no previous version to roll back to");
    if (vendor_rw() < 0) { vendor_ro(); return tgd_fail("cannot remount /vendor read-write"); }
    int fail = swap_current(other) < 0, trash = 0;
    g_drop_failed[0] = 0;
    if (!fail) drop_scan(other, NULL, 1);
    int ro_fail = vendor_ro() < 0;
    if (!fail && !ro_fail) trash = trash_settle(&ro_fail);
    if (fail) return tgd_fail("rollback failed%s", ro_fail ? "; /vendor is NOT read-only" : "");
    tgc_log('I', "tgd", "rolled back from %s to %s", cur, other);
    printf("{\"ok\":true,\"current\":\"%s\",\"removed\":", other);
    tgc_json_str(stdout, g_drop_failed[0] ? NULL : cur);   /* null: it could not be moved, a later finalize retries */
    printf(",\"trash\":%d}\n", trash);
    return ro_fail;
}

/* Everything of the vendor tree but the trash goes: version dirs into it (uninstall then deletes
 * them as trash entries), the rest at once. */
static void rm_vendor_tree(const char *root, int *fail) {
    DIR *d = opendir(root);
    if (!d) { if (tgc_rm_rf(root) < 0) *fail = 1; return; }
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || !strncmp(e->d_name, TRASH, strlen(TRASH))) continue;
        char p[TGC_PATH_MAX];
        snprintf(p, sizeof p, "%s/%s", root, e->d_name);
        struct stat st;
        if (e->d_name[0] == 'v' && lstat(p, &st) == 0 && S_ISDIR(st.st_mode)) {
            if (trash_put(root, e->d_name) < 0) *fail = 1;
        } else if (tgc_rm_rf(p) < 0) {
            *fail = 1;
        }
    }
    closedir(d);
}

/* The version a path below `prefix` belongs to (its first component; for a trash entry the
 * version it holds) in out; 0 when the path is not below `prefix`. */
static int version_below(const char *path, const char *prefix, char *out, size_t n) {
    size_t pl = strlen(prefix);
    if (strncmp(path, prefix, pl) || path[pl] != '/') return 0;
    char first[TGC_PATH_MAX], tb[9];
    const char *s = path + pl + 1, *dir;
    snprintf(first, sizeof first, "%.*s", (int)strcspn(s, "/ "), s);
    snprintf(out, n, "%s", trash_parse(first, tb, &dir) == 0 ? dir : first);
    return 1;
}

/* Whether process `pid` holds a version of ours: a version lock (run/versions/<dir>, which a
 * session's children inherit) or a file of the vendor tree as its executable, an open
 * descriptor or a mapping (programs of versions from before version locks hold no lock). The
 * version goes to `what`. */
static int proc_holds(const char *pid, const char *root, const char *locks, char *what, size_t n) {
    char p[64], t[TGC_PATH_MAX];
    snprintf(p, sizeof p, "/proc/%s/exe", pid);
    ssize_t r = readlink(p, t, sizeof t - 1);
    if (r > 0) {
        t[r] = 0;
        if (version_below(t, root, what, n)) return 1;
    }
    int found = 0;
    snprintf(p, sizeof p, "/proc/%s/fd", pid);
    DIR *fds = opendir(p);
    struct dirent *x;
    while (fds && !found && (x = readdir(fds))) {
        char l[96];
        snprintf(l, sizeof l, "%s/%s", p, x->d_name);
        r = readlink(l, t, sizeof t - 1);
        if (r <= 0) continue;
        t[r] = 0;
        found = version_below(t, locks, what, n) || version_below(t, root, what, n);
    }
    if (fds) closedir(fds);
    snprintf(p, sizeof p, "/proc/%s/maps", pid);
    FILE *f = found ? NULL : fopen(p, "r");
    char *line = NULL;
    size_t cap = 0;
    while (f && !found && getline(&line, &cap, f) > 0) {
        char *at = strchr(line, '/');
        if (!at) continue;
        at[strcspn(at, "\n")] = 0;
        found = version_below(at, root, what, n);
    }
    free(line);
    if (f) fclose(f);
    return found;
}

/* Every process but this one that holds a version of ours, as "pid <pid> (<comm>, <version>)"
 * in out; how many. When /proc shows none, a version lock that is still held counts too. */
static int holders(char *out, size_t n) {
    char root[TGC_PATH_MAX], locks[TGC_PATH_MAX], self[16];
    vendor_root(root, sizeof root);
    tgc_path(locks, sizeof locks, TG_PATH_VERSIONS);
    snprintf(self, sizeof self, "%d", (int)getpid());
    size_t len = 0;
    int found = 0;
    out[0] = 0;
    DIR *pd = opendir("/proc");
    struct dirent *e;
    while (pd && (e = readdir(pd))) {
        char what[96], cp[64], comm[32] = "";
        if (e->d_name[0] < '1' || e->d_name[0] > '9' || !strcmp(e->d_name, self)) continue;
        if (!proc_holds(e->d_name, root, locks, what, sizeof what)) continue;
        snprintf(cp, sizeof cp, "/proc/%s/comm", e->d_name);
        if (tgc_read(cp, comm, sizeof comm) > 0) comm[strcspn(comm, "\n")] = 0;
        found++;
        if (len < n) len += (size_t)snprintf(out + len, n - len, "%spid %s (%s, %s)", len ? ", " : "", e->d_name, comm, what);
    }
    if (pd) closedir(pd);
    if (found) return found;
    DIR *d = opendir(locks);
    while (d && (e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        int fd = version_free(e->d_name);
        if (fd >= 0) close(fd);
        if (fd != -1) continue;
        found++;
        if (len < n) len += (size_t)snprintf(out + len, n - len, "%sa process /proc does not show (%s/%s)", len ? ", " : "", TG_PATH_VERSIONS, e->d_name);
    }
    if (d) closedir(d);
    return found;
}

/* tg-usbd runs from a version until it is stopped (init restarts it otherwise). Its functions
 * stay mounted (no_disconnect): the interfaces go quiet, ADB stays. 1 when it ran and stopped,
 * 0 when it was not running, -1 when it did not stop. */
static int stop_usbd(void) {
    char st[32];
    plat_service_state(TG_INIT_USBD_SERVICE, st, sizeof st);
    if (!st[0] || !strcmp(st, "stopped")) return 0;
    plat_service(TG_INIT_USBD_SERVICE, 0);
    for (int t = 0; t < TG_LIMIT_USBD_STOP_MS; t += 100) {
        plat_service_state(TG_INIT_USBD_SERVICE, st, sizeof st);
        if (!strcmp(st, "stopped")) { tgc_log('I', "tgd", "tg-usbd stopped"); return 1; }
        tgc_sleep_ms(100);
    }
    tgc_log('W', "tgd", "tg-usbd did not stop (%s)", st);
    return -1;
}

/* Uninstall leaves nothing of ours: it removes nothing until no process holds a version any
 * more (the stopped session's last processes get TRASH_WAIT_MS to exit). A refusal names the
 * holders and leaves a working install, tg-usbd running again. */
int cmd_uninstall(int purge, char **argv) {
    run_outside_vendor(argv);
    if (tgd_session_stop(TGD_STOP_WAIT_MS) < 0) return tgd_fail("session did not stop");
    remote_stop_running();
    char st[32];
    plat_service_state(TG_INIT_UI_SERVICE, st, sizeof st);
    if (strcmp(st, "running")) plat_service(TG_INIT_UI_SERVICE, 1);

    char err[200], root[TGC_PATH_MAX], rc[TGC_PATH_MAX], who[600];
    int was_ram = tgd_is_ram();
    if (leave_ram(err, sizeof err) < 0) return tgd_fail("%s", err);
    g_ram = 0;

    vendor_root(root, sizeof root);
    tgc_path(rc, sizeof rc, TG_PATH_BOOT_RC);
    int installed = tgc_exists(root) || tgc_exists(rc), usbd = 0;
    if (installed) {
        usbd = stop_usbd();
        if (usbd < 0) return tgd_fail("uninstall refused, nothing was removed: tg-usbd did not stop");
        int64_t until = tgc_mono_ms() + TRASH_WAIT_MS;
        int held;
        while ((held = holders(who, sizeof who)) && tgc_mono_ms() < until) tgc_sleep_ms(100);
        if (held || vendor_rw() < 0) {
            if (!held && vendor_still_ro() < 0) tgc_log('E', "tgd", "/vendor is NOT read-only%s", g_ro_note);
            if (usbd) plat_service(TG_INIT_USBD_SERVICE, 1);
            if (held) tgc_log('W', "tgd", "uninstall refused: held by %s", who);
            return held ? tgd_fail("uninstall refused, nothing was removed: a version of tinkerglass is held by %s", who)
                        : tgd_fail("uninstall refused, nothing was removed: cannot remount /vendor read-write");
        }
    }

    /* the trigger goes first: whatever fails below, the next boot must not try
     * to load an rc that is on its way out */
    int fail = boot_trigger_remove() < 0, ro_fail = 0, left = 0;
    if (installed) {
        if (remove_rc() < 0) fail = 1;
        rm_vendor_tree(root, &fail);
        left = trash_scan(TRASH_STOPPED, 0, NULL);
        if (!left && rmdir(root) < 0 && tgc_exists(root)) fail = 1;
        ro_fail = vendor_ro() < 0;
    }
    /* what stayed keeps its version lock in run/ (the next uninstall or install must still see
     * who holds it) */
    if (left)
        return tgd_fail("uninstall incomplete: %s stayed on /vendor (%s)%s", g_left ? g_left : "", g_left_why,
                        ro_fail ? "; /vendor is NOT read-only" : "");

    /* user config and data stay unless purged */
    const char *gone[] = { TG_PATH_STATE, TG_PATH_RUN, TG_PATH_STAGE };
    for (size_t i = 0; i < sizeof gone / sizeof gone[0]; i++) {
        char p[TGC_PATH_MAX];
        tgc_path(p, sizeof p, gone[i]);
        tgc_rm_rf(p);
    }
    if (purge) {
        char p[TGC_PATH_MAX];
        tgc_path(p, sizeof p, TG_PATH_DATA_ROOT);
        tgc_rm_rf(p);
    } else {
        tgc_log('I', "tgd", "uninstalled (config and data kept)");
    }
    if (fail) return tgd_fail("uninstall incomplete%s", ro_fail ? "; /vendor is NOT read-only" : "");
    if (ro_fail) return tgd_fail("uninstalled, but /vendor is NOT read-only%s", g_ro_note);
    printf("{\"ok\":true,\"purged\":%s,\"ram\":%s}\n", purge ? "true" : "false", was_ram ? "true" : "false");
    return 0;
}
