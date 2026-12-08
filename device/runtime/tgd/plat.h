/* Platform layer of tgd: everything that differs between the goggles and the
 * host test build (-DTG_HOST). SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef PLAT_H
#define PLAT_H

#include <stddef.h>

int plat_prop_get(const char *name, char *out, size_t n);   /* length, 0 if unset */
int plat_prop_set(const char *name, const char *value);     /* 0 ok */

/* Remount a mount point read-write (rw=1) or read-only (rw=0). */
int plat_remount(const char *mountpoint, int rw);
/* 1 read-only, 0 read-write, -1 unknown */
int plat_is_ro(const char *mountpoint);

/* This process's SELinux context (/proc/self/attr/current), or "" if unknown.
 * Logged once by `tgd boot`: it is the proof of which domain init started us in. */
int plat_self_context(char *out, size_t n);

/* Set the SELinux label of a file (no-op in host builds). */
int plat_set_label(const char *path, const char *label);
/* Current label of a file (no symlink follow); length, or -1 if unknown.
 * Host builds always answer -1. */
int plat_get_label(const char *path, char *out, size_t n);

/* RAM installs: a tmpfs over the vendor root. Host builds simulate the mount with a marker
 * file under $TG_ROOT/mounts/; what was below waits there (`<dir>.under`) until the umount. */
int plat_is_tmpfs(const char *path);                 /* 1 yes, 0 no */
int plat_mount_tmpfs(const char *path, long bytes);  /* 0 ok */
int plat_umount(const char *path);                   /* lazy (MNT_DETACH); 0 ok */

/* Bytes still free for us on the filesystem at `mountpoint`; LLONG_MAX if unknown (a write
 * then reports a full filesystem). Host builds: a simulated tmpfs has its mount size
 * ($TG_TEST_RAM_BYTES if set) minus its content; with $TG_TEST_VENDOR_BYTES, other paths have
 * that minus the files below them (as on the goggles, what a tmpfs hides counts, not its content). */
long long plat_free_bytes(const char *mountpoint);

/* This boot's id (/proc/sys/kernel/random/boot_id, without dashes); 0 ok. Host builds:
 * $TG_TEST_BOOT_ID if set. */
int plat_boot_id(char *out, size_t n);

/* 1 if the key is held or used (pressed, released) during the next window_ms. */
int plat_key_bypass(int code, long window_ms);

/* Start / stop an init service by name (ctl.start / ctl.stop). */
int plat_service(const char *name, int start);
/* "running", "stopped", ... (init.svc.<name>); empty if unknown */
int plat_service_state(const char *name, char *out, size_t n);

#endif
