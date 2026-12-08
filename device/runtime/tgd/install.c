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
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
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

/* 0 removed, 1 retained, -1 on removal error. Don't disturb a live version's paths.
 * Once it looks idle, withdraw its published name and check again: an opener could
 * have raced the first walk. Nothing launches from the installer's .tmp- names. */
static int remove_idle(const char *root, const char *name) {
    char p[TGC_PATH_MAX], tmp[TGC_PATH_MAX];
    snprintf(p, sizeof p, "%s/%s", root, name);
    if (signal(SIGIO, SIG_IGN) == SIG_ERR) goto keep;  /* lease break just before close */
    if (nftw(p, busy_file, 16, FTW_PHYS) != 0) goto keep;
    if (name[0] != 'v') goto remove;
    snprintf(tmp, sizeof tmp, "%s/.tmp-%s", root, name);
    if (rename(p, tmp) < 0) goto fail;
    if (nftw(tmp, busy_file, 16, FTW_PHYS) == 0) { snprintf(p, sizeof p, "%s", tmp); goto remove; }
    if (rename(tmp, p) < 0) { tgc_log('E', "tgd", "cannot rename %s back to %s: %s", tmp, name, strerror(errno)); return -1; }
keep:
    tgc_log('I', "tgd", "kept %s: cannot prove all its files are idle", name);
    return 1;
remove:
    if (tgc_rm_rf(p) == 0) return 0;
fail:
    tgc_log('E', "tgd", "cannot remove %s: %s", name, strerror(errno));
    return -1;
}

static long long vendor_free(void) {
    struct statvfs sv;
    char vm[TGC_PATH_MAX];
    tgc_path(vm, sizeof vm, TG_PATH_VENDOR_MOUNT);
    if (statvfs(vm, &sv) < 0) return LLONG_MAX;
    return (long long)sv.f_bavail * (long long)sv.f_frsize;
}

static int prune_versions(const char *keep1, const char *keep2) {
    char root[TGC_PATH_MAX];
    tgc_path(root, sizeof root, TG_PATH_VENDOR_ROOT);
    DIR *d = opendir(root);
    if (!d) return -1;
    int rc = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        int version = e->d_name[0] == 'v';
        int tmp = !strncmp(e->d_name, ".tmp-", 5);
        if (!version && !tmp) continue;
        if ((keep1 && !strcmp(e->d_name, keep1)) || (keep2 && !strcmp(e->d_name, keep2))) continue;
        int r = remove_idle(root, e->d_name);
        if (!r) tgc_log('I', "tgd", "removed %s", e->d_name);
        if (r < 0) rc = -1;
    }
    closedir(d);
    return rc;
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
    } else {
        long long need = total + 4 * 1024 * 1024;
        if (vendor_free() < need && plat_is_tmpfs(root)) {
            if (leave_ram(err, sizeof err) < 0) { idx_free(&x); return tgd_fail("%s", err); }
        }
        if (vendor_free() < need) {
            /* versions kept while busy may be idle by now; only `current` is a rollback target yet */
            char cur[96];
            tgd_current_dir(cur, sizeof cur);
            if (vendor_rw() == 0) prune_versions(cur[0] ? cur : NULL, NULL);
            if (vendor_ro() < 0) { idx_free(&x); return tgd_fail("/vendor is NOT read-only"); }
        }
        if (vendor_free() < need) {
            idx_free(&x);
            return tgd_fail("not enough space on /vendor (%lld KB needed)", total / 1024);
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
        if (tgc_exists(tmp) && remove_idle(root, strrchr(tmp, '/') + 1) != 0) {
            fail = 1; what = "clear temporary version";
        } else if (write_version(&x, stage, tmp, index_src) < 0 || rename(tmp, dst) < 0) {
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
    /* the new version is current: a cleanup error is logged, it does not fail the commit */
    if (!fail) prune_versions(dirname, prev);
    int ro_fail = vendor_ro() < 0;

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
    if (ro_fail) return tgd_fail("installed, but /vendor is NOT read-only");
    printf("{\"ok\":true,\"dir\":\"%s\",\"previous\":", dirname);
    tgc_json_str(stdout, prev[0] && strcmp(prev, dirname) ? prev : NULL);
    printf(",\"boot_start\":%s,\"ram\":%s,\"tree\":", has_rc && !ram ? "true" : "false", ram ? "true" : "false");
    tgc_json_str(stdout, terr[0] ? terr : NULL);
    printf("}\n");
    return 0;
}

int cmd_finalize(void) {
    char cur[96];
    g_ram = tgd_is_ram();
    tgd_current_dir(cur, sizeof cur);
    if (!cur[0]) return tgd_fail("nothing installed");
    if (vendor_rw() < 0) { vendor_ro(); return tgd_fail("cannot remount /vendor read-write"); }
    prune_versions(cur, NULL);
    if (vendor_ro() < 0) return tgd_fail("/vendor is NOT read-only");
    printf("{\"ok\":true,\"kept\":\"%s\"}\n", cur);
    return 0;
}

int cmd_rollback(const char *target, const char *from) {
    char cur[96], other[96] = "", root[TGC_PATH_MAX];
    g_ram = tgd_is_ram();
    tgd_current_dir(cur, sizeof cur);
    tgc_path(root, sizeof root, TG_PATH_VENDOR_ROOT);
    DIR *d = opendir(root);
    if (!d) return tgd_fail("nothing installed");
    if (from && strcmp(cur, from)) {
        closedir(d);
        return tgd_fail("current is %s, not %s: a later install replaced it", cur, from);
    }
    struct dirent *e;
    int n = 0;
    while ((e = readdir(d))) {
        if (e->d_name[0] != 'v' || !strcmp(e->d_name, cur) || (target && strcmp(e->d_name, target))) continue;
        snprintf(other, sizeof other, "%s", e->d_name);
        n++;
    }
    closedir(d);
    if (n != 1) return tgd_fail(n ? "more than one other version" : "no previous version to roll back to");
    if (vendor_rw() < 0) { vendor_ro(); return tgd_fail("cannot remount /vendor read-write"); }
    int fail = swap_current(other) < 0;
    if (!fail) prune_versions(other, NULL);
    int ro_fail = vendor_ro() < 0;
    if (fail) return tgd_fail("rollback failed%s", ro_fail ? "; /vendor is NOT read-only" : "");
    if (ro_fail) return tgd_fail("rolled back, but /vendor is NOT read-only");
    tgc_log('I', "tgd", "rolled back from %s to %s", cur, other);
    char dropped[TGC_PATH_MAX];
    snprintf(dropped, sizeof dropped, "%s/%s", root, cur);
    printf("{\"ok\":true,\"current\":\"%s\",\"removed\":", other);
    tgc_json_str(stdout, tgc_exists(dropped) ? NULL : cur);
    printf("}\n");
    return 0;
}

/* Retained versions are inert after uninstall (no boot rc or current). */
static int rm_vendor_tree(const char *root) {
    DIR *d = opendir(root);
    if (!d) return errno == ENOENT ? 0 : -1;
    struct dirent *e;
    int fail = 0, kept = 0;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char p[TGC_PATH_MAX];
        snprintf(p, sizeof p, "%s/%s", root, e->d_name);
        int r = e->d_name[0] == 'v' || !strncmp(e->d_name, ".tmp-", 5)
            ? remove_idle(root, e->d_name) : tgc_rm_rf(p);
        if (r > 0) kept = 1;
        if (r < 0) fail = 1;
    }
    closedir(d);
    if (!kept && rmdir(root) < 0 && tgc_exists(root)) fail = 1;
    return fail ? -1 : 0;
}

int cmd_uninstall(int purge) {
    if (tgd_session_stop(TGD_STOP_WAIT_MS) < 0) return tgd_fail("session did not stop");
    char st[32];
    plat_service_state(TG_INIT_UI_SERVICE, st, sizeof st);
    if (strcmp(st, "running")) plat_service(TG_INIT_UI_SERVICE, 1);

    char err[200], root[TGC_PATH_MAX], rc[TGC_PATH_MAX];
    int was_ram = tgd_is_ram();
    if (leave_ram(err, sizeof err) < 0) return tgd_fail("%s", err);
    g_ram = 0;

    /* the trigger goes first: whatever fails below, the next boot must not try
     * to load an rc that is on its way out */
    int fail = boot_trigger_remove() < 0, ro_fail = 0;
    vendor_root(root, sizeof root);
    tgc_path(rc, sizeof rc, TG_PATH_BOOT_RC);
    if (tgc_exists(root) || tgc_exists(rc)) {
        if (vendor_rw() < 0) { vendor_ro(); return tgd_fail("cannot remount /vendor read-write"); }
        if (remove_rc() < 0) fail = 1;
        if (rm_vendor_tree(root) < 0) fail = 1;
        ro_fail = vendor_ro() < 0;
    }

    /* user config and data stay unless purged; state, run and stage go */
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
    if (ro_fail) return tgd_fail("uninstalled, but /vendor is NOT read-only");
    printf("{\"ok\":true,\"purged\":%s,\"ram\":%s}\n", purge ? "true" : "false", was_ram ? "true" : "false");
    return 0;
}
