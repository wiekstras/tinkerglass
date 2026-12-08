/* tgd — tinkerglass launcher, supervisor and installer.
 * SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef TGD_H
#define TGD_H

#include <stdio.h>

#include "tgc.h"
#include "index.h"
#include "plat.h"

#ifndef TG_BUILD_VERSION
#define TG_BUILD_VERSION "dev"
#endif

/* Real path of a contract path, or of a file in a contract dir. */
#define P(buf, abs) tgc_path((buf), sizeof(buf), (abs))
#define PJ(buf, dir, name) tgc_join((buf), sizeof(buf), (dir), (name))

/* Print {"ok":false,"error":...} and return 1. */
int tgd_fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* Load the index of the current version. 0 ok. */
int tgd_load_current(idx_t *x, char *err, int errlen);
/* Name of the directory `current` points to (no path), "" if there is none. -1 if unreadable. */
int tgd_current_dir(char *out, int n);
/* Build properties joined, for the "build changed since install" check. */
void tgd_build_id(char *out, int n);
/* 1 while the vendor root is the RAM install tmpfs (install.c). */
int tgd_is_ram(void);
/* Ask a running session to stop and wait. 0 when stopped (or none ran). */
int tgd_session_stop(int timeout_ms);
/* tgd_session_stop, then the stock UI back if it isn't running. 0 when stopped. */
int tgd_stop_to_stock(void);
/* Ask for a reboot or the power button's power-off; 0 when taken. */
int tgd_power_reboot(void);
int tgd_power_off(void);
/* How long the session may need to wait before stopping a dji_glasses (session.c). */
long tgd_ui_settle_ms(void);
/* How long a stop may take: a UI that just started settles first (up to tgd_ui_settle_ms),
 * then apps, cores and the UI each get their bounded stop. */
#define TGD_STOP_WAIT_MS ((int)tgd_ui_settle_ms() + TG_LIMIT_STOP_TIMEOUT_MS + 6000)

/* Directory tree (tree.c). tree_dir: 0 ok, 1 mode/label not fixable (why set),
 * -1 missing / not a directory. */
int tree_dir(const char *real, mode_t mode, const char *label, int create, int check_only, char *why, size_t n);
/* Create/repair the data tree (+ per-mod dirs of x, may be NULL). 0 ok, 1 warning in err, -1 error. */
int tgd_tree_ensure(const idx_t *x, char *err, int n);
/* Same, read-only. */
int tgd_tree_check(const idx_t *x, char *err, int n);

/* The core processes (cores.c): core.hub's and core.link's, started and supervised by the
 * session. */
typedef struct tgd_core {
    const char *name;          /* for the log: "hub", "link" */
    char path[TGC_PATH_MAX];   /* <resolved version dir>/TG_FILE_HUB or TG_FILE_LINK */
    char argv0[64];
    char arg[TGC_PATH_MAX];    /* its one argument, "" for none (the link: the version dir) */
    int enabled;               /* the index lists it, and the session isn't ending */
    int imu_stopper;           /* the hub: run its MCU stopper if it left the IMU marker */
    pid_t pid;                 /* 0 = not running */
    int64_t started, next, term_at;
    long backoff_ms;
} tgd_core;
#define TGD_CORES 2
typedef struct tgd_cores { tgd_core c[TGD_CORES]; } tgd_cores;
void cores_setup(tgd_cores *s, const char *version_dir, const idx_t *x);
void cores_poll(tgd_cores *s);    /* start when due, notice a death (never blocks) */
void cores_term(tgd_cores *s);    /* SIGTERM, no more restarts (never blocks) */
void cores_term_link(tgd_cores *s);  /* the link only: before the menu's apps are stopped */
void cores_finish(tgd_cores *s);  /* wait, kill what is left, run the IMU stopper if needed (bounded) */
int cores_is_core(const char *base);  /* a core process' binary name (not an app of the menu) */

int cmd_session(int boot, int detach);
/* selinux.c: 0 when the kernel is permissive now, -1 (logged) otherwise */
int selinux_boot_permissive(void);
int cmd_commit(const char *stage, int ram);
/* expect NULL: `finalize`. Else `settle`: refused unless expect is current, then boot start set
 * to `arm` (1/0) under the same lock. */
int cmd_finalize(const char *expect, int arm);
/* arm/disarm boot start; -1 with err */
int tgd_arm(int on, char *err, size_t n);
/* from/to NULL: back to the one other version. Else only while `from` is current, stopping the
 * session after that check. */
int cmd_rollback(const char *from, const char *to);
int cmd_uninstall(int purge);
int cmd_leave_ram(void);
/* usb.c: the tinkerglass USB mode */
void usb_mode_start(void);   /* boot sessions: enter the mode if enabled; never blocks */
int usb_mode_enabled(void);  /* the setting (on unless state/usb_mode says off) */
int usb_mode_active(void);   /* the gadget is bound in the mode now */
int cmd_usb(const char *arg);  /* tgd usb [on|off] */

#endif
