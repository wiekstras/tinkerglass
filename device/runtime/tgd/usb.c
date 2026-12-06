/*
 * The tinkerglass USB mode.
 *
 * Adds tinkerglass' own interfaces next to DJI's unchanged ones:
 *   0 control 0  (usually the web app or tg)
 *   1 control 1  (usually the PC app)
 *   2 mass storage, 3-7 DJI bulk, 8 ADB  (as in DJI's own mode)
 *   9 video
 * The two control interfaces are identical: same protocol, same data. RNDIS is
 * left out to fit the controller's 11 IN / 11 OUT endpoints. boot.rc holds the
 * init side: dji.tinkerglass.usb=1 creates and mounts the functions and starts
 * tg-usbd (it holds their ep0); sys.usb.config=tinkerglass links and binds
 * them; its none action removes our links again, so DJI's own modes (the DUML
 * ADB enable) come back clean. ADB is part of the mode, so after a boot start
 * the goggles need no DUML enable.
 *
 * On by default; `tgd usb off` turns it off from the next boot (state file
 * usb_mode = "off"). A boot session enters it after every boot gate (kill
 * switch, firmware build, the BACK bypass, the attempt ladder), in a detached
 * child so the UI start never waits. A host session (no boot start) can enter
 * it on request: `tgd usb switch`, run in the session's domain, loads boot.rc
 * into init first when a boot has not (the functions and tg-usbd come from it),
 * has init start the switch as a service (`tgd usb enter`: stopping adbd kills
 * everything in its cgroup, so no child of an ADB shell can do it) and answers
 * before the switch, which drops the host's USB connection for a few seconds; the goggles come back as the same USB device, now in the mode,
 * and stay in it until the next power-cycle. Safety: the mode is only entered
 * once tg-usbd's endpoints exist, and if it does not bind, the previous mode
 * comes back.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "tgd.h"

#define GADGET_UDC "/sys/kernel/config/usb_gadget/g1/UDC"
#define PROP_MAX 92   /* PROP_VALUE_MAX */
#define FFS_DIR "/dev/usb-ffs/"
static const char *const EPS[] = {
    FFS_DIR TG_USB_FUNCTIONS_CONTROL0 "/ep2",
    FFS_DIR TG_USB_FUNCTIONS_CONTROL1 "/ep2",
    FFS_DIR TG_USB_FUNCTIONS_VIDEO "/ep2",
};

static void setting_path(char *p, size_t n) { tgc_join(p, n, TG_PATH_STATE, TG_FILE_USB_MODE); }

int usb_mode_enabled(void) {
    char p[TGC_PATH_MAX], v[16] = "";
    setting_path(p, sizeof p);
    if (tgc_read(p, v, sizeof v) < 0) return 1;
    return strncmp(v, "off", 3) != 0;
}

static int eps_ready(void) {
    for (size_t i = 0; i < sizeof EPS / sizeof EPS[0]; i++)
        if (!tgc_exists(EPS[i])) return 0;
    return 1;
}

int usb_mode_active(void) {
    char udc[64] = "", state[PROP_MAX] = "";
    plat_prop_get("sys.usb.state", state, sizeof state);
    if (strcmp(state, TG_USB_CONFIG_MODE)) return 0;
    char p[TGC_PATH_MAX];
    P(p, GADGET_UDC);
    return tgc_read(p, udc, sizeof udc) > 0 && udc[0] != '\n';
}

int usb_daemon_running(void) {
    char st[32] = "";
    plat_service_state(TG_INIT_USBD_SERVICE, st, sizeof st);
    return !strcmp(st, "running");
}

/* Has init parsed boot.rc? A boot start did (ctl.loadrc); a host session may not have. The rc
 * answers a ping; the FunctionFS directory shows an rc from before the ping existed. */
static int rc_loaded(void) {
    char v[PROP_MAX] = "";
    if (tgc_exists(FFS_DIR TG_USB_FUNCTIONS_CONTROL0)) return 1;
    plat_prop_set("dji.tinkerglass.pong", "0");
    plat_prop_set("dji.tinkerglass.ping", "0");
    plat_prop_set("dji.tinkerglass.ping", "1");
    for (int i = 0; i < 15; i++) {
        plat_prop_get("dji.tinkerglass.pong", v, sizeof v);
        if (v[0] == '1') return 1;
        tgc_sleep_ms(100);
    }
    return 0;
}

/* 1 when init has boot.rc: asks it to parse the file when a boot start has not. */
static int ensure_rc(void) {
    if (rc_loaded()) return 1;
    tgc_log('I', "usb", "boot.rc is not loaded (no boot start): asking init to parse it");
    if (plat_prop_set("ctl.loadrc", TG_PATH_BOOT_RC) < 0) {
        tgc_log('W', "usb", "cannot ask init to load boot.rc");
        return 0;
    }
    tgc_sleep_ms(500);
    if (!rc_loaded()) { tgc_log('W', "usb", "init did not load boot.rc"); return 0; }
    return 1;
}

static void enter(void) {
    char was[PROP_MAX] = "";
    plat_prop_get("sys.usb.config", was, sizeof was);
    if (!strcmp(was, TG_USB_CONFIG_MODE)) return;
    if (!ensure_rc()) { tgc_log('W', "usb", "USB stays %s", was); return; }
    if (plat_prop_set("dji.tinkerglass.usb", "1") < 0) {
        tgc_log('W', "usb", "cannot request the functions; USB stays %s", was);
        return;
    }
    int64_t t0 = tgc_mono_ms();
    while (!eps_ready() && tgc_mono_ms() - t0 < 5000) tgc_sleep_ms(100);
    if (!eps_ready()) {
        tgc_log('W', "usb", "tg-usbd not ready after 5 s; USB stays %s", was);
        return;
    }
    tgc_log('I', "usb", "functions ready after %ld ms; switching USB %s -> %s", (long)(tgc_mono_ms() - t0), was, TG_USB_CONFIG_MODE);
    plat_prop_set("sys.usb.config", "none");
    tgc_sleep_ms(1000);
    plat_prop_set("sys.usb.config", TG_USB_CONFIG_MODE);
    t0 = tgc_mono_ms();
    while (!usb_mode_active() && tgc_mono_ms() - t0 < 8000) tgc_sleep_ms(200);
    if (usb_mode_active()) {
        tgc_log('I', "usb", "USB mode bound after %ld ms", (long)(tgc_mono_ms() - t0));
        return;
    }
    tgc_log('W', "usb", "USB mode did not bind; back to %s", was);
    plat_prop_set("sys.usb.config", "none");
    tgc_sleep_ms(1000);
    plat_prop_set("sys.usb.config", was[0] ? was : TG_USB_CONFIG_STOCK);
}

/* Enter the mode in a detached child (about 15 s at most), so the caller never waits. */
static void enter_detached(void) {
    pid_t c = fork();
    if (c < 0) { tgc_log('W', "usb", "fork: cannot switch USB"); return; }
    if (c > 0) { waitpid(c, NULL, 0); return; }
    /* child: detach once more so the supervisor never has to reap it */
    if (fork() != 0) _exit(0);
    /* it may run for ~15 s: hold none of the session's files, above all not its lock (flock
     * locks are shared across fork), or the next start in that time finds a session running.
     * The version lock stays: this process still runs the session's tgd binary. */
    for (int fd = 3; fd < 1024; fd++)
        if (fd != tgd_version_fd) close(fd);
    int null = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (null >= 0) { dup2(null, 0); dup2(null, 1); dup2(null, 2); if (null > 2) close(null); }
    enter();
    _exit(0);
}

void usb_mode_start(void) {
    if (!usb_mode_enabled()) {
        tgc_log('I', "usb", "USB mode off (tgd usb on); USB stays as DJI set it");
        return;
    }
    enter_detached();
}

#define SWITCH_SERVICE "tinkerglass_usbswitch"

/* tgd usb enter (the init service of boot.rc, started by `usb switch`): the switch itself, after
 * a short delay so the host can put SELinux back over the ADB link it is about to lose. It has
 * to run under init: `sys.usb.config=none` makes init stop adbd and kill everything in its
 * cgroup, setsid children of an ADB shell included, which would leave USB unbound. */
static int cmd_usb_enter(void) {
    char v[128];
    if (tgc_self_version(v, sizeof v) == 0) tgc_version_hold(v, 0);   /* held until exit */
    tgc_log('I', "usb", "switching in 3000 ms (init service)");
    tgc_sleep_ms(3000);
    enter();
    printf("{\"ok\":true,\"active\":%s}\n", usb_mode_active() ? "true" : "false");
    return 0;
}

/* tgd usb switch: enter the mode now, in a host session. Has init start the switch as a service
 * (never in this process or a child: see cmd_usb_enter) and answers first. */
static int cmd_usb_switch(void) {
    if (!usb_mode_enabled()) return tgd_fail("the USB mode is off (tgd usb on)");
    if (usb_mode_active() && usb_daemon_running()) {
        printf("{\"ok\":true,\"switching\":false,\"active\":true}\n");
        return 0;
    }
    if (usb_mode_active()) {
        /* bound, but uninstall stopped tg-usbd: a new one rebinds the gadget (rebind_after_restart
         * in usbd.c), which drops ADB for a moment like a switch */
        tgc_log('I', "usb", "USB mode active without tg-usbd: starting it");
        if (plat_service(TG_INIT_USBD_SERVICE, 1) < 0) return tgd_fail("cannot start tg-usbd");
        printf("{\"ok\":true,\"switching\":true,\"active\":true}\n");
        return 0;
    }
    tgc_log('I', "usb", "USB mode requested by the host");
    if (!ensure_rc()) return tgd_fail("init cannot load boot.rc (see tgd log, usb)");
    plat_service(SWITCH_SERVICE, 1);
    char st[32] = "";
    for (int i = 0; i < 20 && !st[0]; i++) {
        tgc_sleep_ms(100);
        plat_service_state(SWITCH_SERVICE, st, sizeof st);
    }
    if (!st[0]) return tgd_fail("init has no " SWITCH_SERVICE " service: an older boot.rc is loaded; restart the goggles once");
    printf("{\"ok\":true,\"switching\":true,\"active\":false}\n");
    return 0;
}

/* tgd usb [on|off|switch]: the setting takes effect at the next boot start */
int cmd_usb(const char *arg) {
    char p[TGC_PATH_MAX];
    if (arg && !strcmp(arg, "switch")) return cmd_usb_switch();
    if (arg && !strcmp(arg, "enter")) return cmd_usb_enter();
    setting_path(p, sizeof p);
    if (arg && !strcmp(arg, "off")) {
        if (tgc_write_atomic(p, "off\n", 4, 0644) < 0) return tgd_fail("cannot write %s", p);
        tgc_log('I', "usb", "USB mode off from the next boot");
    } else if (arg && !strcmp(arg, "on")) {
        if (unlink(p) < 0 && tgc_exists(p)) return tgd_fail("cannot remove %s", p);
        tgc_log('I', "usb", "USB mode on from the next boot");
    } else if (arg) {
        return tgd_fail("usage: tgd usb [on|off|switch]");
    }
    char cfg[PROP_MAX] = "";
    plat_prop_get("sys.usb.config", cfg, sizeof cfg);
    printf("{\"ok\":true,\"enabled\":%s,\"active\":%s,\"config\":\"%s\"}\n",
           usb_mode_enabled() ? "true" : "false", usb_mode_active() ? "true" : "false", cfg);
    return 0;
}
