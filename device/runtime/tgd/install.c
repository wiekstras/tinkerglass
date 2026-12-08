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
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "tgd.h"
#include "boot.h"

/* RAM installs (--ram) write into a tmpfs that tgd mounts over the vendor
 * root: no init rc, gone after a reboot. g_ram is set while the vendor root is
 * that tmpfs; then "vendor rw/ro" are no-ops. */
static int g_ram;

static int vendor_rw(void) { return g_ram ? 0 : plat_remount(TG_PATH_VENDOR_MOUNT, 1); }

/* Put /vendor back to read-only and verify it. */
static int vendor_ro_real(void) {
    sync();
    int r = plat_remount(TG_PATH_VENDOR_MOUNT, 0);
    if (r < 0 || plat_is_ro(TG_PATH_VENDOR_MOUNT) != 1) {
        tgc_log('E', "tgd", "/vendor is NOT read-only");
        return -1;
    }
    return 0;
}

/* Always called on the way out of a /vendor write. */
static int vendor_ro(void) { return g_ram ? 0 : vendor_ro_real(); }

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

static long long vendor_free(void) { return plat_free_bytes(TG_PATH_VENDOR_MOUNT); }

static const char *const receipt_files[] = { NULL, TG_FILE_INSTALL_ID, TG_FILE_INSTALL_ID_NEXT };

static int discard_receipt(int slot) {
    if (!slot) return 0;
    char p[TGC_PATH_MAX], parent[TGC_PATH_MAX];
    PJ(p, TG_PATH_STATE, receipt_files[slot]);
    if (unlink(p) < 0) return errno == ENOENT ? 0 : -1;
    P(parent, TG_PATH_STATE);
    return tgc_fsync_dir(parent);
}

static int save_receipt(int slot, const char *id, const char *dir, const char *previous) {
    char p[TGC_PATH_MAX], parent[TGC_PATH_MAX], line[256];
    PJ(p, TG_PATH_STATE, receipt_files[slot]);
    P(parent, TG_PATH_STATE);
    snprintf(line, sizeof line, "%s %s %s %s\n", g_ram ? "ram" : "vendor", id, dir, previous[0] ? previous : "-");
    if (tgc_write_str(p, line) < 0) return -1;
    return tgc_fsync_dir(parent) < 0 ? 1 : 0;
}

static int new_install_id(int slot, char id[33], const char *dir, const char *previous) {
    unsigned char bytes[16];
    if (getentropy(bytes, sizeof bytes) < 0) return -1;
    for (size_t i = 0; i < sizeof bytes; i++) snprintf(id + 2 * i, 3, "%02x", bytes[i]);
    char p[TGC_PATH_MAX], why[300];
    const char *dirs[] = { TG_PATH_DATA_ROOT, TG_PATH_STATE };
    for (size_t i = 0; i < sizeof dirs / sizeof dirs[0]; i++) {
        tgc_path(p, sizeof p, dirs[i]);
        if (tree_dir(p, TG_TREE_DATA_MODE, TG_TREE_DATA_LABEL, 1, 0, why, sizeof why) < 0) return -1;
    }
    return save_receipt(slot, id, dir, previous);
}

static int read_slot(int slot, const char *dir, const char *id, char previous[96]) {
    char p[TGC_PATH_MAX], line[256], mode[7], token[33], installed[96], prev[96], extra;
    PJ(p, TG_PATH_STATE, receipt_files[slot]);
    if (tgc_read(p, line, sizeof line) <= 0 || sscanf(line, "%6s %32[0-9a-f] %95s %95s %c", mode, token, installed, prev, &extra) != 4 ||
        strlen(token) != 32 || strcmp(mode, g_ram ? "ram" : "vendor") || strcmp(installed, dir) || (id && strcmp(id, token))) return 0;
    if (!strcmp(prev, "-")) prev[0] = 0;
    else if (prev[0] != 'v' || !tgc_valid_token(prev, 95)) return 0;
    if (previous) strcpy(previous, prev);
    return slot;
}

static int read_receipt(const char *dir, const char *id, char previous[96]) {
    int slot = read_slot(1, dir, id, previous);
    return slot ? slot : read_slot(2, dir, id, previous);
}

int tgd_lock_vendor(int flags) {
    char vm[TGC_PATH_MAX];
    tgc_path(vm, sizeof vm, TG_PATH_VENDOR_MOUNT);
    int fd = open(vm, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return -1;
    while (flock(fd, flags) < 0)
        if (errno != EINTR) { close(fd); return -1; }
    return fd;
}

static int lock_vendor(void) {
    if (tgd_lock_vendor(LOCK_EX) < 0) return -1;
    return signal(SIGIO, SIG_IGN) == SIG_ERR ? -1 : 0;
}

/* Every path we change is built on the vendor root, so it must be a directory, not a symlink;
 * under the vendor lock nothing else can rebind it. 0 ok, 1 absent, -1 otherwise. */
static int check_root(void) {
    char root[TGC_PATH_MAX];
    struct stat st;
    vendor_root(root, sizeof root);
    if (lstat(root, &st) < 0) return errno == ENOENT ? 1 : -1;
    if (S_ISDIR(st.st_mode)) return 0;
    tgc_log('E', "tgd", "%s is not a directory%s", TG_PATH_VENDOR_ROOT, S_ISLNK(st.st_mode) ? " (symlink)" : "");
    return -1;
}

/* Start a RAM install: mount a tmpfs over the vendor root. The mount point
 * must exist on /vendor; creating it (once, empty) is the only /vendor write
 * a RAM install can cause. */
static int enter_ram(char *err, size_t n) {
    char root[TGC_PATH_MAX];
    vendor_root(root, sizeof root);
    int r = check_root();
    if (r < 0) { snprintf(err, n, "%s is not a directory", TG_PATH_VENDOR_ROOT); return -1; }
    if (plat_is_tmpfs(root)) return 0;
    char current[96], previous[96];
    if (tgd_current_dir(current, sizeof current) < 0) { snprintf(err, n, "cannot read current"); return -1; }
    if (current[0] && read_receipt(current, NULL, previous) && previous[0]) {
        snprintf(err, n, "finish or revert the pending real update before starting a RAM try");
        return -1;
    }
    if (r > 0) {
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
    char root[TGC_PATH_MAX];
    vendor_root(root, sizeof root);
    if (check_root() < 0) { snprintf(err, n, "%s is not a directory", TG_PATH_VENDOR_ROOT); return -1; }
    if (!plat_is_tmpfs(root)) return 0;
    if (tgd_stop_to_stock() < 0) { snprintf(err, n, "the RAM session did not stop"); return -1; }
    if (plat_umount(root) < 0) { snprintf(err, n, "cannot unmount the RAM install"); return -1; }
    tgc_log('I', "tgd", "RAM install removed");
    /* the directory below is another one */
    if (check_root() < 0) { snprintf(err, n, "%s is not a directory", TG_PATH_VENDOR_ROOT); return -1; }
    return 0;
}

/* End a RAM try now, as a restart would: its session stops, the stock UI comes
 * back and the version on /vendor (if any) is current again. */
int cmd_leave_ram(void) {
    char err[200];
    if (lock_vendor() < 0) return tgd_fail("cannot lock /vendor: %s", strerror(errno));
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
    return tgc_fsync_dir(dst);
}

static int prepare_rc(const char *src) {
    char rc[TGC_PATH_MAX], tmp[TGC_PATH_MAX];
    tgc_path(rc, sizeof rc, TG_PATH_BOOT_RC);
    struct stat st;
    if (lstat(rc, &st) == 0) { if (!S_ISREG(st.st_mode)) return -1; }
    else if (errno != ENOENT) return -1;
    if (!src) return 0;
    char want[4096], have[4096];
    long wl = tgc_read(src, want, sizeof want);
    if (wl <= 0) return -1;
    if (tgc_read(rc, have, sizeof have) == wl && !memcmp(want, have, (size_t)wl)) return 0;
    snprintf(tmp, sizeof tmp, "%s.new", rc);
    unlink(tmp);
    if (tgc_copy_file(src, tmp, 0644) < 0 || plat_set_label(tmp, TG_LABEL_FILE) < 0) { unlink(tmp); return -1; }
    return 1;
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

/* -1 not swapped; 1 swapped, but the directory could not be synced. */
static int swap_current(const char *dirname) {
    char root[TGC_PATH_MAX], tmp[TGC_PATH_MAX], cur[TGC_PATH_MAX];
    tgc_path(root, sizeof root, TG_PATH_VENDOR_ROOT);
    snprintf(tmp, sizeof tmp, "%s/.current.new", root);
    tgc_path(cur, sizeof cur, TG_PATH_CURRENT);
    if (!dirname[0]) {
        if (unlink(cur) < 0) return -1;
    } else {
        unlink(tmp);
        if (symlink(dirname, tmp) < 0) return -1;
        if (rename(tmp, cur) < 0) { unlink(tmp); return -1; }
    }
    if (tgc_fsync_dir(root) == 0) return 0;
    tgc_log('E', "tgd", "cannot sync %s: %s", root, strerror(errno));
    return 1;
}

/* A Linux write lease is refused while *any* other open file description exists,
 * including one held only by an executable or mmap. No PID list or /proc access needed. */
static int busy_file(const char *path, const struct stat *st, int type, struct FTW *walk) {
    (void)walk;
    if (type == FTW_D) return 0;
    if (type != FTW_F || !S_ISREG(st->st_mode)) return 1;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return 1;
    int busy = fcntl(fd, F_SETLEASE, F_WRLCK) < 0;
    close(fd);
    return busy;
}

static int busy(const char *path) { return nftw(path, busy_file, 16, FTW_PHYS) != 0; }

/* An open or exec that resolved a path before a rename becomes a counted reader only later
 * (do_dentry_open), with no time bound. So an idle version on /vendor is only withdrawn to
 * `.retired-<boot id>-<n>-<dir>`, which nothing launches from, and unlinked in a later boot. */
#define RETIRED ".retired-"
/* a commit's unpublished copy; `.tmp-<dir>` was also a withdrawn version's name before */
#define BUILD ".build-"
#define LEGACY ".tmp-"

static int version_name(const char *s) { return s[0] == 'v' && tgc_valid_token(s, 95); }

static int retire(const char *root, const char *boot, const char *name, const char *dir) {
    char from[TGC_PATH_MAX], to[TGC_PATH_MAX];
    struct stat st;
    snprintf(from, sizeof from, "%s/%s", root, name);
    errno = EEXIST;
    for (int i = 0; i < 100; i++) {
        snprintf(to, sizeof to, "%s/" RETIRED "%s-%d-%s", root, boot, i, dir);
        if (lstat(to, &st) == 0) continue;
        if (errno == ENOENT && rename(from, to) == 0) {
            tgc_log('I', "tgd", "retired %s", name);
            return 0;
        }
        break;
    }
    tgc_log('E', "tgd", "cannot retire %s: %s", name, strerror(errno));
    return -1;
}

/* 1 for a name exactly as retire() writes it from another boot, 0 from this one, -1 malformed. */
static int retired_boot(const char *name, const char *boot) {
    const char *id = name + strlen(RETIRED), *p = id;
    for (; p < id + 32; p++)
        if (!isdigit((unsigned char)*p) && (*p < 'a' || *p > 'f')) return -1;
    if (*p++ != '-' || !isdigit((unsigned char)*p) || (*p == '0' && p[1] != '-')) return -1;
    const char *n = p;
    while (isdigit((unsigned char)*p)) p++;
    if (p - n > 2 || *p++ != '-' || !version_name(p)) return -1;
    return strncmp(id, boot, 32) != 0;
}

#define PRUNE_RETIRE 1   /* idle published versions other than keep1/keep2 */

/* Always: deletes aborted commits' copies and, once idle, what an earlier boot retired; retires
 * ambiguous legacy names. A busy published version otherwise keeps its name: a session not yet
 * switched launches from it by absolute path. `waiting`: this boot retired trees that stay. */
static int prune_versions(const char *keep1, const char *keep2, int flags, int *waiting) {
    char root[TGC_PATH_MAX], boot[40], p[TGC_PATH_MAX];
    vendor_root(root, sizeof root);
    if (plat_boot_id(boot, sizeof boot) < 0) {
        tgc_log('E', "tgd", "no boot id: no version retired or removed");
        return -1;
    }
    DIR *d = opendir(root);
    if (!d) {
        if (errno == ENOENT) return 0;
        tgc_log('E', "tgd", "cannot list %s: %s", root, strerror(errno));
        return -1;
    }
    int rc = 0, n = 0;
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(d);
        if (!e) {
            if (errno) { tgc_log('E', "tgd", "cannot list %s: %s", root, strerror(errno)); rc = -1; }
            break;
        }
        const char *s = e->d_name;
        snprintf(p, sizeof p, "%s/%s", root, s);
        if (!strncmp(s, BUILD, strlen(BUILD))) {
            if (tgc_rm_rf(p) < 0) { tgc_log('E', "tgd", "cannot remove %s: %s", s, strerror(errno)); rc = -1; }
        } else if (!strncmp(s, RETIRED, strlen(RETIRED))) {
            int r = retired_boot(s, boot);
            if (r == 0) n++;
            else if (r < 0) tgc_log('W', "tgd", "kept %s: not a name tgd writes", s);
            else if (busy(p)) tgc_log('I', "tgd", "kept %s: cannot prove all its files are idle", s);
            else if (tgc_rm_rf(p) < 0) { tgc_log('E', "tgd", "cannot remove %s: %s", s, strerror(errno)); rc = -1; }
            else tgc_log('I', "tgd", "removed %s", s);
        } else {
            int legacy = !strncmp(s, LEGACY, strlen(LEGACY));
            const char *dir = legacy ? s + strlen(LEGACY) : s;
            if (!version_name(dir) || (keep1 && !strcmp(s, keep1)) || (keep2 && !strcmp(s, keep2))) continue;
            if (!legacy && !(flags & PRUNE_RETIRE)) continue;
            if (busy(p)) { tgc_log('I', "tgd", "kept %s: cannot prove all its files are idle", s); continue; }
            if (retire(root, boot, s, dir) < 0) rc = -1;
            else n++;
        }
    }
    closedir(d);
    if (waiting) *waiting = n > 0;
    return rc;
}

int cmd_commit(const char *stage_arg, int ram) {
    char stage[TGC_PATH_MAX], index_src[TGC_PATH_MAX], err[300];
    tgc_log_echo(0);
    if (lock_vendor() < 0) return tgd_fail("cannot lock /vendor: %s", strerror(errno));
    tgc_path(stage, sizeof stage, stage_arg);
    snprintf(index_src, sizeof index_src, "%s/%s", stage, TG_FILE_INDEX);

    idx_t x;
    if (idx_load(&x, index_src, err, sizeof err) < 0) return tgd_fail("index: %s", err);

    long long total;
    if (verify_stage(&x, stage, &total, err, sizeof err) < 0) { idx_free(&x); return tgd_fail("%s", err); }

    char root[TGC_PATH_MAX], dirname[96], prev[96], tmp[TGC_PATH_MAX], dst[TGC_PATH_MAX];
    idx_dirname(&x, dirname, sizeof dirname);
    vendor_root(root, sizeof root);
    snprintf(tmp, sizeof tmp, "%s/" BUILD "%s", root, dirname);
    snprintf(dst, sizeof dst, "%s/%s", root, dirname);

    if (ram) {
        if (total > TG_LIMIT_RAM_BYTES / 3) {
            idx_free(&x);
            return tgd_fail("too big for a RAM install (%lld KB)", total / 1024);
        }
        if (plat_is_tmpfs(root) && !tgc_is_dir(dst) && plat_free_bytes(TG_PATH_VENDOR_ROOT) < total + 64 * 1024) {
            idx_free(&x);
            return tgd_fail("the RAM try is full (what it replaced stays until it ends): end it, then retry");
        }
    } else {
        long long need = total + 4 * 1024 * 1024;
        int waiting = 0;
        if (vendor_free() < need && plat_is_tmpfs(root) && leave_ram(err, sizeof err) < 0) {
            idx_free(&x);
            return tgd_fail("%s", err);
        }
        if (vendor_free() < need && check_root() == 0) {
            char cur[96], rollback[96] = "";
            if (tgd_current_dir(cur, sizeof cur) < 0) {
                idx_free(&x);
                return tgd_fail("cannot read %s: %s", TG_PATH_CURRENT, strerror(errno));
            }
            int known = !cur[0] || read_receipt(cur, NULL, rollback);
            if (vendor_rw() == 0) prune_versions(cur, rollback, known ? PRUNE_RETIRE : 0, &waiting);
            if (vendor_ro() < 0) { idx_free(&x); return tgd_fail("/vendor is NOT read-only"); }
        }
        if (vendor_free() < need) {
            idx_free(&x);
            if (waiting)
                return tgd_fail("not enough space on /vendor (%lld KB needed): restart the goggles and retry "
                                "(versions replaced since they started are deleted then)", total / 1024);
            return tgd_fail("not enough space on /vendor (%lld KB needed)", total / 1024);
        }
    }

    /* switch between RAM and /vendor only after the stage is known good */
    if ((ram ? enter_ram(err, sizeof err) : leave_ram(err, sizeof err)) < 0) { idx_free(&x); return tgd_fail("%s", err); }
    g_ram = ram;
    if (tgd_current_dir(prev, sizeof prev) < 0) {
        idx_free(&x);
        return tgd_fail("cannot read %s: %s", TG_PATH_CURRENT, strerror(errno));
    }
    int old_slot = read_receipt(prev, NULL, NULL), slot = read_receipt(dirname, NULL, NULL);
    if (!slot) slot = old_slot == 1 ? 2 : 1;
    int identical = !strcmp(prev, dirname);
    if (identical) {
        prev[0] = 0;
        read_receipt(dirname, NULL, prev);
    }

    tgc_log('I', "tgd", "commit %s (%d files, %lld KB)%s", dirname, x.nfiles, total / 1024,
            ram ? " to RAM" : "");
    if (vendor_rw() < 0) { idx_free(&x); vendor_ro(); return tgd_fail("cannot remount /vendor read-write"); }

    int fail = 0, has_rc = x.rc[0] != 0;
    const char *what = "";
    if (!fail && vendor_dir(root, TG_TREE_VENDOR_MODE, TG_TREE_VENDOR_LABEL) < 0) { fail = 1; what = "create vendor root"; }
    int same = !fail && tgc_is_dir(dst);   /* identical content is already installed */
    if (!fail && !same) {
        if (tgc_rm_rf(tmp) < 0) {   /* an aborted commit's: never published */
            fail = 1; what = "clear temporary version";
        } else if (write_version(&x, stage, tmp, index_src) < 0 || rename(tmp, dst) < 0) {
            fail = 1; what = "write version";
            tgc_rm_rf(tmp);
        }
        tgc_fsync_dir(root);
    }
    int rc_ready = 0;
    if (!fail && !ram) {
        char rcsrc[TGC_PATH_MAX];
        snprintf(rcsrc, sizeof rcsrc, "%s/%s", dst, x.rc);
        rc_ready = prepare_rc(has_rc ? rcsrc : NULL);
        if (rc_ready < 0) { fail = 1; what = "prepare boot rc"; }
    }
    char id[33] = "";
    int receipt = fail ? -1 : new_install_id(slot, id, dirname, prev);
    if (!fail && receipt != 0) { fail = 1; what = receipt > 0 ? "receipt directory not synced" : "record install ID"; }
    int sw = fail ? -1 : identical ? 0 : swap_current(dirname);
    char rc[TGC_PATH_MAX], rc_tmp[TGC_PATH_MAX];
    P(rc, TG_PATH_BOOT_RC);
    snprintf(rc_tmp, sizeof rc_tmp, "%s.new", rc);
    if (sw >= 0 && !ram && (rc_ready ? rename(rc_tmp, rc) : !has_rc ? remove_rc() : 0) < 0) {
        fail = 1;
        what = identical || swap_current(prev) == 0 ? "publish boot rc; current unchanged" : "publish boot rc; could not restore current";
    }
    if (rc_ready > 0) unlink(rc_tmp);
    if (!fail && sw) { fail = 1; what = sw > 0 ? "sync current (it is swapped)" : "swap current"; }
    /* the new version is current: a cleanup error is logged, it does not fail the commit */
    if (!fail) {
        if (discard_receipt(3 - slot) < 0) tgc_log('W', "tgd", "could not remove inactive install receipt");
        prune_versions(dirname, prev, PRUNE_RETIRE, NULL);
    }
    int ro_fail = vendor_ro() < 0;

    char terr[300] = "";
    if (!fail && tgd_tree_ensure(&x, terr, sizeof terr) != 0) tgc_log('E', "tgd", "data tree: %s", terr);
    if (!fail) {
        char b[300], p[TGC_PATH_MAX];
        tgd_build_id(b, sizeof b);
        strncat(b, "\n", sizeof b - strlen(b) - 1);
        tgc_join(p, sizeof p, TG_PATH_STATE, TG_FILE_BUILD);
        tgc_write_str(p, b);
        if (!ram && !has_rc && tgd_arm(0, err, sizeof err) < 0) { fail = 1; what = err; }
        tgc_rm_rf(stage);
    }
    idx_free(&x);
    char published[96];
    if ((fail || ro_fail) && receipt >= 0 && (identical || sw >= 0) &&
        tgd_current_dir(published, sizeof published) == 0 && !strcmp(published, dirname)) {
        char msg[420];
        snprintf(msg, sizeof msg, "receipt %s published for %s (previous: %s), but %s%s", id, dirname,
                 prev[0] ? prev : "none", fail ? what : "read-only remount failed", ro_fail ? "; /vendor is NOT read-only" : "");
        printf("{\"ok\":false,\"error\":"); tgc_json_str(stdout, msg);
        printf(",\"install_id\":\"%s\",\"dir\":\"%s\",\"previous\":", id, dirname);
        tgc_json_str(stdout, prev[0] ? prev : NULL); puts("}");
        return 1;
    }
    if (fail) return tgd_fail("commit failed: %s%s", what, ro_fail ? "; /vendor is NOT read-only" : "");
    if (ro_fail) return tgd_fail("installed, but /vendor is NOT read-only");
    printf("{\"ok\":true,\"dir\":\"%s\",\"install_id\":\"%s\",\"previous\":", dirname, id);
    tgc_json_str(stdout, prev[0] && strcmp(prev, dirname) ? prev : NULL);
    printf(",\"boot_start\":%s,\"ram\":%s,\"tree\":", has_rc && !ram ? "true" : "false", ram ? "true" : "false");
    tgc_json_str(stdout, terr[0] ? terr : NULL);
    printf("}\n");
    return 0;
}

int cmd_finalize(const char *expect, const char *id, int arm) {
    char cur[96];
    if (lock_vendor() < 0) return tgd_fail("cannot lock /vendor: %s", strerror(errno));
    g_ram = tgd_is_ram();
    if (check_root() < 0) return tgd_fail("%s is not a directory", TG_PATH_VENDOR_ROOT);
    if (tgd_current_dir(cur, sizeof cur) < 0) return tgd_fail("cannot read %s: %s", TG_PATH_CURRENT, strerror(errno));
    if (!cur[0]) return tgd_fail("nothing installed");
    if (expect && strcmp(cur, expect)) return tgd_fail("current is %s, not %s: a later install replaced it", cur, expect);
    int slot = read_receipt(cur, id, NULL);
    if (id && !slot) return tgd_fail("a later install replaced it, or the install ID is missing");
    if (expect && !tgd_session_healthy(cur)) return tgd_fail("no healthy session running %s", cur);
    if (id && save_receipt(slot, id, cur, "") != 0) return tgd_fail("cannot mark the version healthy");
    if (!id && discard_receipt(slot) < 0) return tgd_fail("cannot clear the pending install");
    if (vendor_rw() < 0) { vendor_ro(); return tgd_fail("cannot remount /vendor read-write"); }
    int clean = prune_versions(cur, NULL, PRUNE_RETIRE, NULL) == 0;
    if (vendor_ro() < 0) return tgd_fail("%s/vendor is NOT read-only", clean ? "" : "cleanup failed (see the log); ");
    /* /vendor is read-only again: a cleanup failure is a warning, the install stands */
    char berr[300] = "";
    int boot_failed = expect && tgd_arm(arm, berr, sizeof berr) < 0;
    printf("{\"ok\":%s,\"kept\":\"%s\",\"cleanup\":", boot_failed ? "false" : "true", cur);
    tgc_json_str(stdout, clean ? NULL : "failed (see the log)");
    printf(",\"boot\":");
    tgc_json_str(stdout, expect && !boot_failed ? (arm ? "armed" : "off") : NULL);
    if (boot_failed) { printf(",\"error\":"); tgc_json_str(stdout, berr); }
    printf("}\n");
    return boot_failed ? 1 : 0;
}

/* `swapped` tells the installer whether `current` changed, also when the command failed. */
static int rollback_result(int swapped, const char *current, const char *err) {
    printf("{\"ok\":%s,\"swapped\":%s,\"current\":", err ? "false" : "true", swapped ? "true" : "false");
    tgc_json_str(stdout, current);
    if (err) { printf(",\"error\":"); tgc_json_str(stdout, err); }
    printf("}\n");
    return err ? 1 : 0;
}

int cmd_rollback(const char *from, const char *id, const char *to) {
    char cur[96], other[96] = "", root[TGC_PATH_MAX];
    if (lock_vendor() < 0) return tgd_fail("cannot lock /vendor: %s", strerror(errno));
    g_ram = tgd_is_ram();
    vendor_root(root, sizeof root);
    int r = check_root();
    if (r != 0) return tgd_fail("%s", r > 0 ? "nothing installed" : "the vendor root is not a directory");
    if (tgd_current_dir(cur, sizeof cur) < 0) return tgd_fail("cannot read %s: %s", TG_PATH_CURRENT, strerror(errno));
    if (from && strcmp(cur, from))
        return tgd_fail("current is %s, not %s: a later install replaced it", cur[0] ? cur : "nothing", from);
    char previous[96];
    int slot = read_receipt(cur, id, previous);
    if (id && !slot) return tgd_fail("a later install replaced it, or the install ID is missing");
    if (to && strcmp(to, previous)) return tgd_fail("not this install's rollback target");
    DIR *d = opendir(root);
    if (!d) return tgd_fail("cannot list %s: %s", root, strerror(errno));
    struct dirent *e;
    int n = 0;
    while ((e = readdir(d))) {
        if (!version_name(e->d_name) || !strcmp(e->d_name, cur) || (to && strcmp(e->d_name, to))) continue;
        snprintf(other, sizeof other, "%s", e->d_name);
        n++;
    }
    closedir(d);
    if (n != 1) return tgd_fail(n ? "more than one other version" : "no previous version to roll back to");
    char path[TGC_PATH_MAX], indexed[96], why[200];
    struct stat st;
    snprintf(path, sizeof path, "%s/%s", root, other);
    if (lstat(path, &st) < 0 || !S_ISDIR(st.st_mode)) return tgd_fail("rollback target is not a directory");
    snprintf(path, sizeof path, "%s/%s/%s", root, other, TG_FILE_INDEX);
    idx_t x;
    if (lstat(path, &st) < 0 || !S_ISREG(st.st_mode) || idx_load(&x, path, why, sizeof why) < 0)
        return tgd_fail("invalid index for rollback target %s", other);
    idx_dirname(&x, indexed, sizeof indexed);
    idx_free(&x);
    if (strcmp(indexed, other)) return tgd_fail("index does not match rollback target %s", other);
    if (from && tgd_stop_to_stock() < 0) return tgd_fail("session did not stop");
    if (discard_receipt(read_receipt(other, NULL, NULL)) < 0) return tgd_fail("cannot invalidate the restored version's old receipt");
    if (vendor_rw() < 0) { vendor_ro(); return rollback_result(0, cur, "cannot remount /vendor read-write"); }
    int sw = swap_current(other);
    if (sw == 0) {
        if (discard_receipt(slot) < 0) tgc_log('W', "tgd", "could not remove inactive install receipt");
        prune_versions(other, NULL, PRUNE_RETIRE, NULL);
    }
    int ro_fail = vendor_ro() < 0;
    if (sw < 0) return rollback_result(0, cur, ro_fail ? "rollback failed; /vendor is NOT read-only" : "rollback failed");
    tgc_log('I', "tgd", "rolled back from %s to %s", cur, other);
    if (sw > 0 || ro_fail)
        return rollback_result(1, other, sw > 0 && ro_fail ? "rolled back, but not synced and /vendor is NOT read-only"
                                         : sw > 0 ? "rolled back, but current is not synced"
                                                  : "rolled back, but /vendor is NOT read-only");
    return rollback_result(1, other, NULL);
}

static int rm_vendor_tree(const char *root, int *left) {
    char cur[TGC_PATH_MAX];
    tgc_path(cur, sizeof cur, TG_PATH_CURRENT);
    int fail = unlink(cur) < 0 && errno != ENOENT;
    if (prune_versions(NULL, NULL, PRUNE_RETIRE, NULL) < 0) fail = 1;
    DIR *d = opendir(root);
    if (!d) return -1;
    struct dirent *e;
    while ((e = readdir(d))) {
        const char *s = e->d_name;
        if (!strcmp(s, ".") || !strcmp(s, "..")) continue;
        if (s[0] == 'v' || !strncmp(s, RETIRED, strlen(RETIRED)) || !strncmp(s, LEGACY, strlen(LEGACY))) { (*left)++; continue; }
        char p[TGC_PATH_MAX];
        snprintf(p, sizeof p, "%s/%s", root, s);
        if (tgc_rm_rf(p) < 0) fail = 1;
    }
    closedir(d);
    if (!*left && rmdir(root) < 0) fail = 1;
    return fail ? -1 : 0;
}

int cmd_uninstall(int purge) {
    if (lock_vendor() < 0) return tgd_fail("cannot lock /vendor: %s", strerror(errno));
    if (tgd_stop_to_stock() < 0) return tgd_fail("session did not stop");

    char err[200], root[TGC_PATH_MAX];
    int was_ram = tgd_is_ram();
    if (leave_ram(err, sizeof err) < 0) return tgd_fail("%s", err);
    g_ram = 0;

    /* the trigger goes first: whatever fails below, the next boot must not try
     * to load an rc that is on its way out */
    int fail = boot_trigger_remove() < 0, ro_fail = 0, left = 0;
    vendor_root(root, sizeof root);
    int r = check_root();
    if (r < 0) return tgd_fail("%s is not a directory", TG_PATH_VENDOR_ROOT);
    if (r == 0) {
        if (vendor_rw() < 0) { vendor_ro(); return tgd_fail("cannot remount /vendor read-write"); }
        if (remove_rc() < 0) fail = 1;
        if (rm_vendor_tree(root, &left) < 0) fail = 1;
        ro_fail = vendor_ro() < 0;
        if (left) tgc_log('I', "tgd", "%d version entries retained on /vendor", left);
    }

    /* user config and data stay unless purged; state, run and stage go */
    const char *gone[] = { TG_PATH_STATE, TG_PATH_RUN, TG_PATH_STAGE, TG_PATH_UPLOADS };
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
    if (ro_fail) return tgd_fail("uninstalled, but /vendor is NOT read-only");
    printf("{\"ok\":true,\"purged\":%s,\"ram\":%s,\"left\":%d}\n", purge ? "true" : "false", was_ram ? "true" : "false", left);
    return 0;
}
